#include <graphics/accel2d_damage.h>
#include <graphics/accel2d_driver3.h>
#include <graphics/diagnostic_log.h>
#include <graphics/gpu_runtime.h>
#include <graphics/window/paint.h>
#include <graphics/window/paint_batch.h>
#include <graphics/window_gpu.h>
#include <graphics/retained_image.h>
#include <graphics/perf.h>
#include <errno.h>
#include <krlibc.h>
#include <cpu/lock.h>
#include <graphics/window/paint_controls.h>
#include <proto.hpp>
#include <syscall/xapi_user.h>

extern "C" bool gfx_retained_image_can_recycle(const GfxRetainedImage *) __attribute__((weak));

struct PaintCheckpoint
{
    G2DSurface *surface;
    uint64_t    bytes;
};

// Each layer can keep a committed and a pending version. Wallpaper is
// exclusive to the desktop and has its own budget, so a large wallpaper
// cannot consume the reservation for ordinary Paint checkpoints.
static constexpr uint64_t checkpoint_budget = G2D_DEVICE_CACHE_BYTES / 4;
static uint64_t           checkpoint_bytes[PAINT_CHECKPOINT_COUNT];

static bool reserve_checkpoint(PaintCheckpointLayer layer, uint64_t bytes)
{
    if (bytes > checkpoint_budget / 2) return false;
    auto *usage = &checkpoint_bytes[layer];
    uint64_t used = __atomic_load_n(usage, __ATOMIC_RELAXED);
    do
    {
        if (bytes > checkpoint_budget - used) return false;
    } while (!__atomic_compare_exchange_n(usage, &used, used + bytes, true, __ATOMIC_RELAXED,
                                         __ATOMIC_RELAXED));
    return true;
}

static void release_checkpoint(unsigned layer, PaintCheckpoint checkpoint)
{
    g2d_surface_release(checkpoint.surface);
    if (checkpoint.bytes) __atomic_fetch_sub(&checkpoint_bytes[layer], checkpoint.bytes, __ATOMIC_RELAXED);
}

// Private, unpublished sheets reuse the existing draw APIs. Only the owning
// thread may draw into a surface. The compositor sees pixels only at commit.
struct PaintState
{
    PaintState *next;
    uint64_t token, user_window;
    pcb_t owner;
    tcb_t thread;
    WINDOWLS *window;
    SHEET *source;
    uint64_t source_generation, source_identity;
    SHEET target;
    WINDOWLS target_window;
    WINDOW_HANDLE target_handle;
    size_t capacity;
    unsigned references;
    bool active, preparing, retired, explicit_damage, source_retained, source_aligned;
    int x1, y1, x2, y2;
    PaintControls *controls;
    uint64_t controls_generation, frame_controls_generation;
    bool manages_controls;
    PaintBatch *fill_batch;
    PaintCheckpoint checkpoints[PAINT_CHECKPOINT_COUNT], pending_checkpoints[PAINT_CHECKPOINT_COUNT];
};

static spin_t paint_lock = SPIN_INIT;
static PaintState *paint_states;
static uint64_t paint_sequence;

struct PaintSpare
{
    const SHEET      *sheet;
    uint64_t          identity, generation;
    GfxRetainedImage *image;
    G2DDamage         difference; // Last publication writes, relative to the retained surface.
    uint64_t          bytes;
};

// Reserve at most one quarter of the device cache across four windows. The
// last published image remains immutable while its predecessor is private.
static constexpr unsigned paint_spare_capacity = 4;
static constexpr uint64_t paint_spare_budget = G2D_DEVICE_CACHE_BYTES / 4;
static PaintSpare paint_spares[paint_spare_capacity];
static unsigned paint_spare_count;
static uint64_t paint_spare_bytes;

// Oldest first. All list changes hold paint_lock; destruction is outside it.
static PaintSpare remove_paint_spare_locked(unsigned index)
{
    const auto spare = paint_spares[index];
    --paint_spare_count;
    for (unsigned i = index; i < paint_spare_count; ++i)
        paint_spares[i] = paint_spares[i + 1];
    paint_spares[paint_spare_count] = {};
    paint_spare_bytes -= spare.bytes;
    return spare;
}

static PaintSpare take_paint_spare_locked(const SHEET *sheet, uint64_t identity,
                                          const uint64_t *generation)
{
    if (!sheet) return {};
    for (unsigned i = 0; i < paint_spare_count; ++i)
    {
        const auto &entry = paint_spares[i];
        if (entry.sheet == sheet && (!generation || (entry.identity == identity && entry.generation == *generation)))
            return remove_paint_spare_locked(i);
    }
    return {};
}

static PaintSpare take_paint_spare(const SHEET *sheet, uint64_t identity = 0, const uint64_t *generation = nullptr)
{
    spin_lock(&paint_lock);
    const auto spare = take_paint_spare_locked(sheet, identity, generation);
    spin_unlock(&paint_lock);
    return spare;
}

// Called under the window gate. Transfers the retired image only on success.
static bool remember_paint_spare(PaintSpare spare)
{
    G2DSurfaceDesc desc{};
    if (!spare.sheet || !spare.image || g2d_surface_describe(gfx_retained_image_surface(spare.image), &desc) != G2D_OK)
        return false;
    spare.bytes = desc.stride_bytes * desc.height;
    if (!spare.bytes || spare.bytes > paint_spare_budget) return false;

    PaintSpare evicted[paint_spare_capacity]{};
    unsigned count = 0;
    spin_lock(&paint_lock);
    if (auto older = take_paint_spare_locked(spare.sheet, 0, nullptr); older.image)
        evicted[count++] = older;
    while (paint_spare_count == paint_spare_capacity || paint_spare_bytes > paint_spare_budget - spare.bytes)
        evicted[count++] = remove_paint_spare_locked(0);
    paint_spares[paint_spare_count++] = spare;
    paint_spare_bytes += spare.bytes;
    spin_unlock(&paint_lock);
    for (unsigned i = 0; i < count; ++i) gfx_retained_image_release(evicted[i].image);
    return true;
}

void window_paint_drop_live_spare(const SHEET *sheet)
{
    gfx_retained_image_release(take_paint_spare(sheet).image);
}

void window_paint_rearm_live(const SHEET *sheet)
{
    window_paint_drop_live_spare(sheet);
    for (WINDOWLS *window = xwmii ? xwmii->start : nullptr; window; window = window->next)
    {
        if (window->w_sheet != sheet) continue;
        window->automatic_paint = WindowPaintAdmission::Initial;
        break;
    }
}

static bool caller_alive(tcb_t task)
{
    return task && task->parent_group && task->status != DEATH && task->status != OUT &&
           task->parent_group->status != DEATH && task->parent_group->status != OUT;
}

static void release_state(PaintState *state)
{
    if (!state) return;
    spin_lock(&paint_lock);
    bool destroy = --state->references == 0;
    spin_unlock(&paint_lock);
    if (destroy)
    {
        destroy_paint_controls(state->controls);
        paint_batch_destroy(state->fill_batch);
        for (unsigned layer = 0; layer < PAINT_CHECKPOINT_COUNT; ++layer)
        {
            release_checkpoint(layer, state->pending_checkpoints[layer]);
            release_checkpoint(layer, state->checkpoints[layer]);
        }
        free(state->target.buffer);
        free(state);
    }
}

void window_paint_note_control_change(SHEET *sheet)
{
    if (!sheet) return;
    spin_lock(&paint_lock);
    for (PaintState *state = paint_states; state; state = state->next)
        if (state->source == sheet) ++state->controls_generation;
    spin_unlock(&paint_lock);
}

bool window_paint_manages_controls(SHEET *sheet)
{
    bool managed = false;
    spin_lock(&paint_lock);
    for (PaintState *state = paint_states; state; state = state->next)
        if (state->source == sheet && state->manages_controls) { managed = true; break; }
    spin_unlock(&paint_lock);
    return managed;
}

bool window_paint_render_control(SHEET *sheet, int x, int y, int width, int height,
                                 void (*render)(SHEET *, void *), void *context)
{
    // Input dispatch owns the window lifetime lock. Render a complete widget
    // outside the sheet lock, then publish just its small rectangle. This also
    // keeps a cursor flush from observing half a native key/drag update.
    if (!sheet || x < 0 || y < 0 || width <= 0 || height <= 0 || width > (int)sheet->width ||
        height > (int)sheet->height || x > (int)sheet->width - width || y > (int)sheet->height - height)
        return false;
    if (window_gpu_materialize_sheet(sheet)) return false;
    SHEET target = {};
    target.width = width;
    target.height = height;
    target.buffer = malloc((size_t)width * height * sizeof(SHEET_BUFFER));
    if (!target.buffer) return false;
    lock_sheet_manager();
    for (int row = 0; row < height; ++row)
        memcpy((SHEET_BUFFER *)target.buffer + (size_t)row * width,
               (SHEET_BUFFER *)sheet->buffer + (size_t)(y + row) * sheet->width + x,
               (size_t)width * sizeof(SHEET_BUFFER));
    unlock_sheet_manager();
    render(&target, context);
    lock_sheet_manager();
    for (int row = 0; row < height; ++row)
        memcpy((SHEET_BUFFER *)sheet->buffer + (size_t)(y + row) * sheet->width + x,
               (SHEET_BUFFER *)target.buffer + (size_t)row * width, (size_t)width * sizeof(SHEET_BUFFER));
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    free(target.buffer);
    return true;
}

bool window_paint_is_handle(uint64_t handle)
{
    return (handle & XPAINT_HANDLE_MASK) == XPAINT_HANDLE_TAG;
}

static PaintState *acquire_surface(uint64_t token)
{
    tcb_t task = get_current_task();
    if (!task) return NULL;
    PaintState *result = NULL;
    spin_lock(&paint_lock);
    for (PaintState *state = paint_states; state; state = state->next)
    {
        if (state->active && !state->retired && state->token == token && state->thread == task &&
            state->owner == task->parent_group)
        {
            state->references++;
            result = state;
            break;
        }
    }
    spin_unlock(&paint_lock);
    return result;
}

static bool surface_syscall(uint64_t number)
{
    switch (number)
    {
    case XAPI_GET_WIN_SZIE:
    case XAPI_DRAW_POINT: case XAPI_DRAW_LINE: case XAPI_DRAW_RECT: case XAPI_DRAW_RECT_FILL:
    case XAPI_DRAW_TEXT: case XAPI_DRAW_TEXT_L: case XAPI_DRAW_TEXT_SW:
    case XAPI_DRAW_BMP: case XAPI_DRAW_PNG: case XAPI_DRAW_PICTURE: case XAPI_DRAW_SVG: case XAPI_DRAW_FA:
    case XAPI_READBUFFER: case XAPI_WRITEBUFFER: case XAPI_READBUFFERA: case XAPI_WRITEBUFFERA:
    case XAPI_REFRESH_WINDOW: case XAPI_REFRESH_PART_WINDOW: return true;
    default: return false;
    }
}

WindowPaintCall::WindowPaintCall(uint64_t number, uint64_t handle) : state(NULL), valid(true)
{
    if (!window_paint_is_handle(handle)) return;
    if (surface_syscall(number)) state = acquire_surface(handle);
    valid = state != NULL;
}

WindowPaintCall::~WindowPaintCall()
{
    release_state((PaintState *)state);
}

static G2DSurfaceView paint_view(PaintState *state)
{
    G2DSurfaceView view{};
    g2d_view_init_packed(&view, state->target.buffer, state->target.width, state->target.height,
                         G2D_RGBA8888, G2D_ACCESS_READ_WRITE);
    return view;
}

static G2DRect paint_client_rect(const PaintState *state)
{
    const bool framed = window_has_server_frame(&state->target_window);
    return {framed ? 12 : 0, framed ? 27 : 0, uint32_t(state->target_window.width),
            uint32_t(state->target_window.height)};
}

WINDOW_HANDLE *window_paint_resolve(uint64_t handle)
{
    // The graphics syscall guard pins the state until the entire draw returns,
    // including image decoding and text rendering outside all metadata locks.
    PaintState *state = acquire_surface(handle);
    if (!state) return NULL;
    const bool ready = paint_batch_flush(state->fill_batch, paint_view(state));
    WINDOW_HANDLE *result = ready ? &state->target_handle : nullptr;
    release_state(state);
    return result;
}

WINDOW_HANDLE *window_paint_resolve_deferred(uint64_t handle)
{
    PaintState *state = acquire_surface(handle);
    if (!state) return NULL;
    WINDOW_HANDLE *result = paint_batch_failed(state->fill_batch) ? nullptr : &state->target_handle;
    release_state(state);
    return result;
}

static PaintState *acquire_target(const SHEET *sheet)
{
    PaintState *state = nullptr;
    tcb_t task = get_current_task();
    spin_lock(&paint_lock);
    for (PaintState *entry = paint_states; entry; entry = entry->next)
        if (&entry->target == sheet && entry->active && !entry->retired && entry->thread == task)
        {
            state = entry;
            ++state->references;
            break;
        }
    spin_unlock(&paint_lock);
    return state;
}

bool window_paint_fills(WINDOW_HANDLE *handle, const G2DRect *rects, uint32_t count, G2DColor color)
{
    if (!handle || !handle->is_paint_surface) return false;
    PaintState *state = acquire_target(handle->WindowNodePtr->w_sheet);
    if (!state) return false;
    bool recorded = paint_batch_fills(&state->fill_batch, paint_view(state), rects, count, color,
                                      graphics_gpu_live_paint_enabled() || graphics_gpu_nvidia_paint_enabled());
    release_state(state);
    return recorded;
}

bool window_paint_image(SHEET *sheet, int32_t x, int32_t y, const G2DSurfaceView &source,
                        const G2DRect &rect, uint32_t type, uint32_t mode)
{
    PaintState *state = acquire_target(sheet);
    if (!state) return false;
    const bool native = graphics_gpu_live_paint_enabled();
    const bool keep_picture = native && state->target_window.type == XWIN_DESKTOP &&
                              type == G2D_OP_COMPOSITE && mode == G2D_BLEND_LEGACY_COVERAGE;
    bool recorded = paint_batch_image(&state->fill_batch, paint_view(state), x, y, source, rect, type, mode,
                                      native || graphics_gpu_nvidia_paint_enabled(), keep_picture);
    release_state(state);
    return recorded;
}

bool window_paint_composite_layers(SHEET *sheet, int32_t x, int32_t y, const G2DSurfaceView *layers, uint32_t count)
{
    if (!graphics_gpu_live_paint_enabled()) return false;
    PaintState *state = acquire_target(sheet);
    if (!state) return false;
    const bool recorded = paint_batch_composite_layers(&state->fill_batch, paint_view(state), x, y, layers, count);
    release_state(state);
    return recorded;
}

static bool contains_live_rect(const G2DRect &bounds, const G2DRect &rect)
{
    const G2DRect overlap = g2d_damage_intersection(bounds, rect);
    return overlap.width && overlap.width == rect.width && overlap.height == rect.height;
}

static bool live_backing_fits(const G2DRect &canvas)
{
    // The destination, its complete background and a bitmap source must
    // fit together while the batch is in flight.
    return g2d_damage_pixels(canvas) <= G2D_DEVICE_CACHE_BYTES / (3 * sizeof(SHEET_BUFFER));
}

static G2DRect live_paint_canvas(WINDOW_HANDLE *handle, const G2DRect &damage, bool overwrite, bool allow_backing,
                                const G2DOperation *ops = nullptr, uint32_t count = 0,
                                WindowGpuLayer *seed = nullptr, uint64_t *generation = nullptr)
{
    if (!handle || handle->is_paint_surface) return {};
    WINDOWLS *window = handle->WindowNodePtr;
    tcb_t task = get_current_task();
    if (!window || window->type != XWIN_NORMAL || !window->w_sheet || !caller_alive(task) ||
        !window->w_task || task->parent_group != window->w_task->parent_group)
        return {};
    SHEET *sheet = window->w_sheet;
    const bool framed = window_has_server_frame(window);
    const G2DRect client{framed ? 12 : 0, framed ? 27 : 0, window->width, window->height};
    if (!sheet->buffer || !client.width || !client.height ||
        uint64_t(client.x) + client.width > sheet->width || uint64_t(client.y) + client.height > sheet->height)
        return {};
    if (!contains_live_rect(client, damage)) return {};

    lock_sheet_manager();
    const auto *layer = window_gpu_layer_locked(sheet);
    G2DRect canvas{};
    const bool full = overwrite && damage.width == client.width && damage.height == client.height;
    if (layer && layer->preserve_alpha)
    {
        const G2DRect resident{layer->x, layer->y, layer->source.width, layer->source.height};
        if (contains_live_rect(client, resident))
        {
            if (full) canvas = client;
            else if (contains_live_rect(resident, damage))
            {
                canvas = resident;
                if (seed) window_gpu_snapshot_locked(sheet, seed);
            }
            else
            {
                if (overwrite && paint_batch_can_start_live(damage) && contains_live_rect(damage, resident))
                    canvas = damage;
                else
                {
                    const G2DRect joined = g2d_damage_bounds(resident, damage);
                    const uint64_t overlap = g2d_damage_pixels(g2d_damage_intersection(resident, damage));
                    const bool covered = overwrite && paint_batch_can_start_live(damage) &&
                        g2d_damage_pixels(joined) == g2d_damage_pixels(resident) + g2d_damage_pixels(damage) - overlap;
                    // The bitmap preflight has no command yet. Use the same
                    // size threshold there as for a single separated draw.
                    const bool separated = !overlap && count <= 1 && paint_batch_can_start_live(damage);
                    // The bounding box of an outline can enclose a resident
                    // layer without a single edge touching it.
                    bool touches = overlap && count <= 1;
                    for (uint32_t i = 0; overlap && !touches && i < count; ++i)
                        touches = g2d_damage_intersection(resident, live_paint_destination(ops[i])).width != 0;
                    if (paint_batch_can_start_live(joined) &&
                        (covered || ((touches || separated) && allow_backing && live_backing_fits(joined))))
                    {
                        canvas = joined;
                        if (seed) window_gpu_snapshot_locked(sheet, seed);
                    }
                }
            }
        }
    }
    else if (!layer && (overwrite || (allow_backing && live_backing_fits(damage))) &&
             (window->automatic_paint == WindowPaintAdmission::Initial ||
              (full && window->automatic_paint == WindowPaintAdmission::NeedsFullOverwrite)) &&
             paint_batch_can_start_live(damage))
        // After a CPU readback, reenter only on a complete replacement.
        // Opening another partial layer would repeatedly migrate the same pixels.
        canvas = damage;
    if (generation) *generation = sheet->buffer_generation;
    unlock_sheet_manager();
    return canvas;
}

bool window_paint_accepts_live_bitmap(WINDOW_HANDLE *handle, const G2DRect &area)
{
    return graphics_gpu_live_paint_enabled() && (g2d_driver_capabilities() & G2D_CAP_BLIT) &&
           live_paint_canvas(handle, area, true, true).width;
}

static bool live_background_matches(G2DSurface *snapshot, const SHEET &sheet, const G2DRect &area)
{
    G2DSurfaceMap mapped{};
    if (g2d_cpu_begin(snapshot, G2D_ACCESS_READ, &mapped) != G2D_OK) return false;
    const auto *pixels = static_cast<const SHEET_BUFFER *>(sheet.buffer);
    const auto *saved = static_cast<const uint8_t *>(mapped.view.pixels);
    bool same = true;
    for (uint32_t y = 0; same && y < area.height; ++y)
        same = memcmp(pixels + size_t(area.y + y) * sheet.width + area.x, saved + y * mapped.view.desc.stride_bytes,
                      size_t(area.width) * sizeof(SHEET_BUFFER)) == 0;
    return g2d_cpu_end(&mapped, nullptr) == G2D_OK && same;
}

struct LiveWindowBacking
{
    G2DRect          regions[4]{};
    LivePaintBacking seed{};
    uint64_t         pixels{};

    ~LiveWindowBacking()
    {
        for (auto *strip : seed.strips) g2d_surface_release(strip);
    }

    bool capture(const SHEET &sheet)
    {
        G2DSurfaceView backing{};
        for (uint32_t i = 0; i < 4; ++i)
        {
            if (!regions[i].width) continue;
            if (!pixels && g2d_view_init_packed(&backing, sheet.buffer, sheet.width, sheet.height, G2D_RGBA8888,
                                                G2D_ACCESS_READ) != G2D_OK)
                return false;
            seed.strips[i] = paint_batch_snapshot_pixels(backing, regions[i]);
            if (!seed.strips[i]) return false;
            pixels += g2d_damage_pixels(regions[i]);
        }
        return true;
    }

    bool matches(const SHEET &sheet) const
    {
        for (uint32_t i = 0; i < 4; ++i)
            if (seed.strips[i] && !live_background_matches(seed.strips[i], sheet, regions[i])) return false;
        return true;
    }
};

WindowDrawResult window_paint_live_draw(WINDOW_HANDLE *handle, const G2DOperation *ops, uint32_t count)
{
    using Result = WindowDrawResult;
    if (!graphics_gpu_live_paint_enabled() || !ops || !count || count > max_live_paint_ops)
        return Result::Fallback;
    G2DRect damage{};
    uint64_t capabilities = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        switch (ops[i].type)
        {
        case G2D_OP_FILL: capabilities |= G2D_CAP_FILL; break;
        case G2D_OP_BLIT: capabilities |= G2D_CAP_BLIT; break;
        case G2D_OP_COMPOSITE: capabilities |= G2D_CAP_COMPOSITE; break;
        default: return Result::Fallback;
        }
        damage = g2d_damage_bounds(damage, live_paint_destination(ops[i]));
    }
    const uint64_t supported = g2d_driver_capabilities();
    if ((supported & capabilities) != capabilities) return Result::Fallback;
    const G2DRect first_overwrite = live_paint_overwrite(ops[0]);
    const bool overwrite = count == 1 && first_overwrite.width;
    const bool allow_backing = (supported & G2D_CAP_BLIT) &&
                               (count == 1 || capabilities == G2D_CAP_FILL || capabilities == G2D_CAP_COMPOSITE);
    WindowGpuLayer seed{};
    uint64_t generation = 0;
    const G2DRect canvas = live_paint_canvas(handle, damage, overwrite, allow_backing, ops, count, &seed, &generation);
    if (!canvas.width) return Result::Fallback;
    if (seed.image && !(supported & G2D_CAP_BLIT))
    {
        window_gpu_release_layer(&seed);
        return Result::Fallback;
    }

    WINDOWLS *window = handle->WindowNodePtr;
    SHEET *sheet = window->w_sheet;
    const void *pixels = sheet->buffer;
    const uint32_t width = sheet->width, height = sheet->height;
    const uint64_t identity = window->lifetime_id;
    const uint64_t owner_pid = get_current_task()->parent_group->pid;
    const uint64_t session = graphics_perf_paint_session(owner_pid);
    const G2DRect local{0, 0, canvas.width, canvas.height};
    const bool expanded = seed.image && (seed.source.width != canvas.width || seed.source.height != canvas.height);
    const G2DRect placement{seed.x - canvas.x, seed.y - canvas.y, seed.source.width, seed.source.height};
    LiveWindowBacking backing;
    if (expanded)
        live_paint_backing_regions(canvas, {seed.x, seed.y, seed.source.width, seed.source.height},
                                  first_overwrite, backing.regions);
    else if (!seed.image && !overwrite)
        backing.regions[0] = canvas;
    // The window gate pins the CPU regions until the private snapshots exist.
    if (!backing.capture(*sheet))
    {
        window_gpu_release_layer(&seed);
        return Result::Fallback;
    }
    const auto admission = window->automatic_paint;
    const bool opening = !seed.image && admission != WindowPaintAdmission::Attempted;
    if (opening) window->automatic_paint = WindowPaintAdmission::Attempted;
    auto spare = gfx_retained_image_can_recycle ? take_paint_spare(sheet, identity, &generation) : PaintSpare{};
    if (!window_lifetime_pause())
    {
        if (spare.image && !remember_paint_spare(spare)) gfx_retained_image_release(spare.image);
        if (opening) window->automatic_paint = admission;
        window_gpu_release_layer(&seed);
        return Result::Fallback;
    }
    // The spare was removed from lookup under the lifetime gate. Existing
    // snapshot, scanout and queue references can only retire from here.
    if (spare.image && !gfx_retained_image_can_recycle(spare.image))
    {
        gfx_retained_image_release(spare.image);
        spare = {};
    }
    G2DSurface *source = seed.image ? gfx_retained_image_surface(seed.image) : backing.seed.strips[0];
    const PaintSurfaceReuse reuse{gfx_retained_image_surface(spare.image), spare.difference.bounds()};
    G2DSurface *surface = nullptr;
    GfxRetainedImage *image = nullptr, *retired = nullptr;
    LivePaintCompletion proof{};
    if (paint_batch_complete_live(canvas, source, seed.image ? seed.source : local, ops, count, &surface, &proof,
                                  spare.image && !backing.pixels ? &reuse : nullptr, expanded ? &placement : nullptr,
                                  expanded ? &backing.seed : nullptr) == G2D_OK)
    {
        if (proof.reused)
        {
            image = spare.image;
            spare = {};
        }
        else gfx_retained_image_from_surface(surface, &image);
    }
    g2d_surface_release(surface);
    gfx_retained_image_release(spare.image);
    window_lifetime_lock();

    Result result = Result::Stale;
    // A move leaves client coordinates compatible. A close, resize or reuse
    // of the window address can retire every pointer saved before the wait.
    if (window_contains(xwmii, window) && window->lifetime_id == identity && window->w_sheet == sheet &&
        sheet->buffer == pixels && sheet->width == width && sheet->height == height && caller_alive(get_current_task()))
    {
        result = Result::Fallback;
        // CPU writes outside the old GPU layer need not bump its generation.
        // Revalidate every copied background strip before taking ownership.
        const bool ready = image && backing.matches(*sheet);
        lock_sheet_manager();
        if (ready && sheet->buffer_generation == generation &&
            window_gpu_publish_paint_locked(sheet, {image, local, canvas.x, canvas.y, true, true}, &retired))
            result = Result::Published;
        unlock_sheet_manager();
    }
    if (result == Result::Published)
    {
        // A complete replacement may retire an unrelated crop. Its storage
        // can be reused later, with no claim that any of its pixels match.
        const bool replaced_canvas = overwrite && damage.width == canvas.width && damage.height == canvas.height;
        const bool compatible_seed = !expanded && retired == seed.image && !seed.source.x && !seed.source.y;
        const G2DRect difference{damage.x - canvas.x, damage.y - canvas.y, damage.width, damage.height};
        if (gfx_retained_image_can_recycle && (replaced_canvas || compatible_seed) &&
            remember_paint_spare({sheet, identity, sheet->buffer_generation, retired, {{difference}, 1}, 0}))
            retired = nullptr;
        else window_paint_drop_live_spare(sheet);
        static uint32_t seen;
        const uint32_t bit = 1U << (ops[0].type + (source ? 4U : 0U));
        if (!(__atomic_fetch_or(&seen, bit, __ATOMIC_RELAXED) & bit) &&
            !try_write_serial_fmt("gpu paint: live type=%u seed=%u commands=%u seed_pixels=%llu width=%u height=%u\n",
                                  ops[0].type, unsigned(source != nullptr), proof.commands,
                                  (unsigned long long)proof.seed_pixels, damage.width, damage.height))
            __atomic_fetch_and(&seen, ~bit, __ATOMIC_RELAXED);
        if (session)
            graphics_diagnostics_printf("GFXPERF LIVE_DRAW session=%llu pid=%llu type=%u ops=%u device=%u "
                                        "seed=%u seed_copies=%u seed_pixels=%llu canvas_pixels=%llu width=%u height=%u "
                                        "reused=%u cpu_seed=%u mode=%u cpu_seed_pixels=%llu\n",
                                        (unsigned long long)session, (unsigned long long)owner_pid, ops[0].type,
                                        count, proof.commands, unsigned(source != nullptr), proof.seed_copies,
                                        (unsigned long long)proof.seed_pixels,
                                        (unsigned long long)g2d_damage_pixels(canvas), damage.width, damage.height,
                                        unsigned(proof.reused), unsigned(backing.pixels != 0), ops[0].mode,
                                        (unsigned long long)backing.pixels);
    }
    gfx_retained_image_release(retired);
    gfx_retained_image_release(image);
    window_gpu_release_layer(&seed);
    return result;
}

bool window_paint_flush(WINDOW_HANDLE *handle)
{
    if (!handle || !handle->is_paint_surface) return true;
    PaintState *state = acquire_target(handle->WindowNodePtr->w_sheet);
    if (!state) return false;
    const bool ready = paint_batch_flush(state->fill_batch, paint_view(state));
    release_state(state);
    return ready;
}

bool window_paint_refresh(WINDOW_HANDLE *handle, int x1, int y1, int x2, int y2)
{
    if (!handle || !handle->is_paint_surface) return false;
    spin_lock(&paint_lock);
    for (PaintState *state = paint_states; state; state = state->next)
    {
        if (&state->target_handle != handle) continue;
        if (!state->explicit_damage)
        {
            state->x1 = x1; state->y1 = y1; state->x2 = x2; state->y2 = y2;
            state->explicit_damage = true;
        }
        else
        {
            if (x1 < state->x1) state->x1 = x1;
            if (y1 < state->y1) state->y1 = y1;
            if (x2 > state->x2) state->x2 = x2;
            if (y2 > state->y2) state->y2 = y2;
        }
        break;
    }
    spin_unlock(&paint_lock);
    return true;
}

// Called under the window lifetime lock. Never dereference an untrusted handle.
static WINDOWLS *owned_window(uint64_t handle, pcb_t owner)
{
    if (!handle || !xwmii) return NULL;
    for (WINDOWLS *window = xwmii->start; window; window = window->next)
        if (window->ime_user_handle == handle && window->w_task && window->w_task->parent_group == owner)
            return window;
    return NULL;
}

static void snapshot_paint_frame(void *destination, const void *source, uint32_t sheet_width, uint32_t sheet_height,
                                  uint32_t left, uint32_t top, uint32_t width, uint32_t height)
{
    // Skip the overlap owned by the retained GPU image. The CPU backing
    // supplies the frame and the rest of the client.
    auto       *out    = static_cast<uint8_t *>(destination);
    const auto *in     = static_cast<const uint8_t *>(source);
    const size_t pitch = size_t(sheet_width) * sizeof(SHEET_BUFFER);
    const size_t right = size_t(left + width) * sizeof(SHEET_BUFFER);
    const size_t side  = size_t(left) * sizeof(SHEET_BUFFER);
    if (top) memcpy(out, in, size_t(top) * pitch);
    if (side || right < pitch)
        for (uint32_t y = top; y < top + height; ++y)
        {
            const size_t offset = size_t(y) * pitch;
            if (side) memcpy(out + offset, in + offset, side);
            if (right < pitch) memcpy(out + offset + right, in + offset + right, pitch - right);
        }
    const size_t bottom = size_t(top + height) * pitch;
    if (top + height < sheet_height)
        memcpy(out + bottom, in + bottom, size_t(sheet_height - top - height) * pitch);
}

static int64_t begin_paint(uint64_t handle, uint64_t width, uint64_t height)
{
    tcb_t task = get_current_task();
    if (!handle || !caller_alive(task) || !sht_img || !width || !height || width > 16384 || height > 16384)
        return -EINVAL;
    PaintState *state = NULL;
    spin_lock(&paint_lock);
    for (PaintState *entry = paint_states; entry; entry = entry->next)
    {
        if (entry->owner != task->parent_group || entry->user_window != handle) continue;
        if (entry->active || entry->preparing)
        {
            spin_unlock(&paint_lock);
            return -EBUSY;
        }
        state = entry;
        state->references++;
        state->preparing = true;
        break;
    }
    spin_unlock(&paint_lock);

    if (!state)
    {
        state = (PaintState *)calloc(1, sizeof(PaintState));
        if (!state) return -ENOMEM;
        state->references = 1; // Current call; the registry adds its own reference.
        state->owner = task->parent_group;
        state->user_window = handle;
        state->preparing = true;
        window_lifetime_lock();
        WINDOWLS *window = owned_window(handle, state->owner);
        spin_lock(&paint_lock);
        bool duplicate = false;
        for (PaintState *entry = paint_states; entry; entry = entry->next)
            if (entry->owner == state->owner && entry->user_window == handle) duplicate = true;
        bool publish = window && caller_alive(task) && !duplicate;
        if (publish)
        {
            state->window = window;
            state->references++;
            state->next = paint_states;
            paint_states = state;
        }
        spin_unlock(&paint_lock);
        window_lifetime_unlock();
        if (!publish)
        {
            release_state(state);
            return duplicate ? -EBUSY : -EBADF;
        }
    }

    // Measure, allocate with all metadata locks released, then validate again.
    int64_t result = -EAGAIN;
    uint32_t sheet_width = 0, sheet_height = 0;
    window_lifetime_lock();
    WINDOWLS *window = owned_window(handle, task->parent_group);
    if (window == state->window && window->width == width && window->height == height && window->w_sheet)
    {
        sheet_width = window->w_sheet->width;
        sheet_height = window->w_sheet->height;
    }
    window_lifetime_unlock();
    size_t bytes = (size_t)sheet_width * sheet_height * sizeof(SHEET_BUFFER);
    if (bytes && sheet_width <= 16432 && sheet_height <= 16432)
    {
        if (bytes > state->capacity)
        {
            void *buffer = malloc(bytes);
            if (!buffer) result = -ENOMEM;
            else
            {
                free(state->target.buffer);
                state->target.buffer = buffer;
                state->capacity = bytes;
            }
        }
        if (state->capacity >= bytes)
        {
            bool retained_client = false, aligned_seed = false;
            G2DRect retained_overlap{};
            window_lifetime_lock();
            window = owned_window(handle, task->parent_group);
            spin_lock(&paint_lock);
            bool usable = !state->retired && caller_alive(task);
            spin_unlock(&paint_lock);
            if (usable && window == state->window && window->w_sheet && window->width == width &&
                window->height == height && window->w_sheet->width == sheet_width &&
                window->w_sheet->height == sheet_height)
            {
                WindowGpuLayer layer{};
                lock_sheet_manager();
                window_gpu_snapshot_locked(window->w_sheet, &layer);
                unlock_sheet_manager();
                if (layer.image)
                {
                    G2DSurface *seed = gfx_retained_image_surface(layer.image);
                    G2DSurfaceDesc desc{};
                    const bool framed = window_has_server_frame(window);
                    const int left = framed ? 12 : 0;
                    const int top = framed ? 27 : 0;
                    if (layer.preserve_alpha && layer.x >= left && layer.y >= top &&
                        uint64_t(layer.x - left) + layer.source.width <= width &&
                        uint64_t(layer.y - top) + layer.source.height <= height &&
                        g2d_surface_describe(seed, &desc) == G2D_OK)
                    {
                        retained_overlap = {layer.x, layer.y, layer.source.width, layer.source.height};
                        const bool same_frame = layer.x == left && layer.y == top &&
                            layer.source.x == left && layer.source.y == top &&
                            layer.source.width == width && layer.source.height == height &&
                            desc.width == sheet_width && desc.height == sheet_height;
                        retained_client = same_frame ? paint_batch_seed(&state->fill_batch, seed, layer.source)
                            : paint_batch_seed_resized(&state->fill_batch, seed, layer.source, retained_overlap);
                        aligned_seed = retained_client && same_frame;
                    }
                    if (!retained_client && window_gpu_materialize(window)) usable = false;
                }
                window_gpu_release_layer(&layer);
            }
            if (usable && window == state->window && window->width == width && window->height == height &&
                window->w_sheet && window->w_sheet->width == sheet_width && window->w_sheet->height == sheet_height)
            {
                lock_sheet_manager();
                state->source = window->w_sheet;
                state->source_generation = state->source->buffer_generation;
                state->source_identity = window->lifetime_id;
                state->source_retained = retained_client;
                state->source_aligned = aligned_seed;
                if (retained_client)
                    snapshot_paint_frame(state->target.buffer, state->source->buffer, sheet_width, sheet_height,
                                         retained_overlap.x, retained_overlap.y,
                                         retained_overlap.width, retained_overlap.height);
                else
                    memcpy(state->target.buffer, state->source->buffer, bytes);
                state->target.width = sheet_width;
                state->target.height = sheet_height;
                unlock_sheet_manager();
                memset(&state->target_window, 0, sizeof(state->target_window));
                state->target_window.w_sheet = &state->target;
                state->target_window.width = width;
                state->target_window.height = height;
                state->target_window.type = window->type;
                state->target_window.client_decorated = window->client_decorated;
                state->target_window.w_task = task;
                memset(&state->target_handle, 0, sizeof(state->target_handle));
                state->target_handle.WindowNodePtr = &state->target_window;
                state->target_handle.is_paint_surface = true;
                spin_lock(&paint_lock);
                if (!state->retired && caller_alive(task))
                {
                    state->thread = task;
                    state->token = XPAINT_HANDLE_TAG | (++paint_sequence & ~XPAINT_HANDLE_MASK);
                    state->explicit_damage = false;
                    state->frame_controls_generation = state->controls_generation;
                    state->active = true;
                    result = (int64_t)state->token;
                }
                spin_unlock(&paint_lock);
            }
            window_lifetime_unlock();
        }
    }
    if (result < 0) paint_batch_discard(state->fill_batch);
    spin_lock(&paint_lock);
    state->preparing = false;
    spin_unlock(&paint_lock);
    release_state(state);
    return result;
}

static int64_t finish_paint(uint64_t handle, uint64_t token, bool commit)
{
    PaintState *state = acquire_surface(token);
    if (!state) return -EBADF;
    if (state->user_window != handle)
    {
        release_state(state);
        return -EBADF;
    }
    int64_t result = commit ? -EAGAIN : 0;
    const bool desktop = state->target_window.type == XWIN_DESKTOP;
    const uint64_t perf_session = commit ? graphics_perf_paint_session(state->owner->pid) : 0;
    int bx = 0, by = 0, x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    GfxRetainedImage *image = nullptr, *retired_image = nullptr;
    PaintBatchCompletion proof{};
    G2DRect traced_crop{};
    if (commit)
    {
        WINDOW_HANDLE *drawing = &state->target_handle;
        x1 = state->explicit_damage ? state->x1 : drawing->dirty_x1;
        y1 = state->explicit_damage ? state->y1 : drawing->dirty_y1;
        x2 = state->explicit_damage ? state->x2 : drawing->dirty_x2;
        y2 = state->explicit_damage ? state->y2 : drawing->dirty_y2;
        const auto client = paint_client_rect(state);
        const int left = client.x, top = client.y;
        const int right = left + int(client.width), bottom = top + int(client.height);
        if (x1 < left) x1 = left;
        if (y1 < top) y1 = top;
        if (x2 > right) x2 = right;
        if (y2 > bottom) y2 = bottom;
        const bool full = x1 == left && y1 == top && x2 == right && y2 == bottom;
        const bool has_checkpoint = state->pending_checkpoints[PAINT_CHECKPOINT_SCENE].surface ||
                                    state->pending_checkpoints[PAINT_CHECKPOINT_WALLPAPER].surface;
        bool ready = !has_checkpoint || full;
        if (!ready) result = -EINVAL;
        bool keep_spare = false;
        G2DRect uploaded_patch{}, publication{};
        // A partial publication keeps the old pixels outside the selected damage
        // in the retained seed or in the live CPU sheet.
        if (ready && !state->controls && x1 < x2 && y1 < y2)
        {
            G2DSurface *completed = nullptr;
            publication = {x1, y1, uint32_t(x2 - x1), uint32_t(y2 - y1)};
            // If a previous native image still owns live pixels, an earlier
            // private CPU barrier must not let this crop replace that image.
            const bool nvidia_paint = graphics_gpu_nvidia_paint_enabled();
            const bool native_paint = graphics_gpu_live_paint_enabled();
            const bool crop = !full && !state->source_retained && (native_paint || nvidia_paint);
            const bool eligible_spare = !full && state->source_aligned && native_paint &&
                                        gfx_retained_image_can_recycle;
            auto spare = eligible_spare ? take_paint_spare(state->source, state->source_identity,
                                                          &state->source_generation) : PaintSpare{};
            if (spare.image && !gfx_retained_image_can_recycle(spare.image))
            {
                gfx_retained_image_release(spare.image);
                spare = {};
            }
            const PaintSurfaceReuse reuse{gfx_retained_image_surface(spare.image), spare.difference.bounds(),
                                         &spare.difference};
            if (paint_batch_complete_device(state->fill_batch, paint_view(state), &completed,
                                            full ? nullptr : &publication, &proof, crop ? &uploaded_patch : nullptr,
                                            nvidia_paint, native_paint, spare.image ? &reuse : nullptr) == G2D_OK)
            {
                if (spare.image && completed == reuse.target)
                {
                    image = spare.image;
                    spare = {};
                }
                else ready = gfx_retained_image_from_surface(completed, &image) == G2D_OK;
                g2d_surface_release(completed);
                if (!ready) result = -ENOMEM;
                keep_spare = eligible_spare && proof.seeded;
            }
            // A failed submission may have already updated the private spare.
            gfx_retained_image_release(spare.image);
        }
        // No metadata lock or window gate spans a fence, snapshot allocation,
        // readback or replay. A lost GPU seed fails closed instead of exposing
        // the stale CPU sheet as a supposedly successful new frame.
        if (ready && !image && !paint_batch_flush(state->fill_batch, paint_view(state)))
        {
            ready = false;
            result = -EIO;
        }
        window_lifetime_lock();
        WINDOWLS *window = owned_window(handle, state->owner);
        spin_lock(&paint_lock);
        bool controls_current = !state->retired && state->controls_generation == state->frame_controls_generation;
        spin_unlock(&paint_lock);
        if (ready && window == state->window && window->lifetime_id == state->source_identity &&
            window->w_sheet == state->source && controls_current)
        {
            uint64_t expected_generation = state->source_generation;
            uint64_t published_generation = 0;
            lock_sheet_manager();
            const bool current = window->w_sheet->buffer_generation == expected_generation;
            unlock_sheet_manager();
            if (!image && current)
            {
                // A partial CPU commit must preserve the previous image's
                // untouched client pixels before retiring its GPU layer. The
                // private target may contain drawing outside explicit damage.
                if (window_gpu_materialize(window))
                {
                    ready = false;
                    result = -EIO;
                }
                else expected_generation = window->w_sheet->buffer_generation;
            }
            lock_sheet_manager();
            SHEET *source = window->w_sheet;
            if (ready && source->buffer_generation == expected_generation && source->width == state->target.width &&
                source->height == state->target.height)
            {
                if (image)
                {
                    const bool recover_on_loss = graphics_gpu_live_paint_enabled();
                    const WindowGpuLayer layer = uploaded_patch.width
                        ? WindowGpuLayer{image, uploaded_patch, x1, y1, true, recover_on_loss}
                        : WindowGpuLayer{image, {left, top, uint32_t(right - left), uint32_t(bottom - top)},
                                         left, top, true, recover_on_loss};
                    if (window_gpu_publish_paint_locked(source, layer, &retired_image))
                    {
                        result = 0;
                        published_generation = source->buffer_generation;
                    }
                }
                else
                {
                    // Retire a previous native image together with the CPU
                    // pixels. An older retained scene keeps its own image pin.
                    if (x1 < x2 && y1 < y2)
                    {
                        retired_image = window_gpu_detach_locked(source);
                        if (retired_image) ++source->buffer_generation;
                    }
                    for (int y = y1; y < y2 && x1 < x2; y++)
                    {
                        size_t offset = (size_t)y * source->width + x1;
                        memcpy((SHEET_BUFFER *)source->buffer + offset, (SHEET_BUFFER *)state->target.buffer + offset,
                               (size_t)(x2 - x1) * sizeof(SHEET_BUFFER));
                    }
                    if (x1 < x2 && y1 < y2) sheet_manager_note_mutation();
                    result = 0;
                }
                bx = source->bx; by = source->by;
            }
            unlock_sheet_manager();
            if (result == 0)
            {
                const G2DDamage difference = proof.writes.count ? proof.writes : G2DDamage{{publication}, 1};
                if (keep_spare && remember_paint_spare({source, state->source_identity, published_generation,
                                                        retired_image, difference, 0}))
                    retired_image = nullptr;
                else window_paint_drop_live_spare(source);
            }
            if (result == 0 && state->controls)
            {
                publish_paint_controls(state->source, state->controls);
                spin_lock(&paint_lock);
                state->manages_controls = true;
                spin_unlock(&paint_lock);
                // A removed/moved dropdown retires its popup after publication,
                // outside the sheet/paint metadata locks. Identical layouts keep it open.
                reconcile_dropdown_popup();
            }
        }
        window_lifetime_unlock();
        if (perf_session && result == 0 && x1 < x2 && y1 < y2)
        {
            graphics_perf_paint_published(perf_session, image ? &proof : nullptr);
            if (image && proof.overwritten_pixels)
                graphics_diagnostics_printf("GFXPERF PAINT_INIT session=%llu pid=%llu width=%u height=%u "
                                            "copied=%llu skipped=%llu submissions=%u device=%u\n",
                                            (unsigned long long)perf_session, (unsigned long long)state->owner->pid,
                                            state->target.width, state->target.height,
                                            (unsigned long long)proof.initialized_pixels,
                                            (unsigned long long)proof.overwritten_pixels,
                                            proof.submissions, proof.device_commands);
            if (image && proof.partial && proof.seeded)
                graphics_diagnostics_printf("GFXPERF PAINT_PARTIAL session=%llu pid=%llu canvas=%ux%u damage=%ux%u "
                                            "seed_pixels=%llu reused=%u token=%llu\n",
                                            (unsigned long long)perf_session, (unsigned long long)state->owner->pid,
                                            state->target.width, state->target.height, publication.width,
                                            publication.height, (unsigned long long)proof.seed_pixels,
                                            unsigned(proof.reused), (unsigned long long)token);
            if (image && uploaded_patch.width && proof.device_commands)
            {
                traced_crop = publication;
                graphics_diagnostics_printf("GFXPERF PAINT_CROP session=%llu pid=%llu token=%llu "
                                            "damage=%d,%d,%u,%u seed_pixels=%llu "
                                            "fills=%u blits=%u composites=%u submissions=%u device=%u\n",
                                            (unsigned long long)perf_session, (unsigned long long)state->owner->pid,
                                            (unsigned long long)token, x1 - left, y1 - top,
                                            uploaded_patch.width, uploaded_patch.height,
                                            (unsigned long long)proof.seed_pixels, proof.fills, proof.blits,
                                            proof.composites, proof.submissions, proof.device_commands);
            }
        }
    }
    const bool checkpoint_restored = image && proof.checkpoint_blits && result == 0;
    const bool wallpaper_restored = image && proof.wallpaper_blits && result == 0;
    const bool opaque_wallpaper_restored = wallpaper_restored && proof.opaque_wallpaper_blits;
    // An aligned partial seed preserves the pixels between disjoint writes.
    // A first or resized window canvas still publishes the normal damage.
    const bool refresh_regions = image && state->source_aligned && proof.writes.count > 1 &&
                                 (desktop || (proof.partial && proof.seeded));
    gfx_retained_image_release(retired_image);
    gfx_retained_image_release(image);
    paint_batch_discard(state->fill_batch);
    spin_lock(&paint_lock);
    PaintControls *retired_controls = state->controls;
    const bool publish = commit && result == 0 && !state->retired;
    uint32_t saved = 0;
    PaintCheckpoint retired[PAINT_CHECKPOINT_COUNT]{};
    for (unsigned layer = 0; layer < PAINT_CHECKPOINT_COUNT; ++layer)
    {
        auto &pending = state->pending_checkpoints[layer];
        retired[layer] = pending;
        if (publish && pending.surface)
        {
            retired[layer] = state->checkpoints[layer];
            state->checkpoints[layer] = pending;
            saved |= 1U << layer;
        }
        pending = {};
    }
    state->controls = NULL;
    state->active = false;
    spin_unlock(&paint_lock);
    for (unsigned layer = 0; layer < PAINT_CHECKPOINT_COUNT; ++layer)
        release_checkpoint(layer, retired[layer]);
    destroy_paint_controls(retired_controls);
    if (desktop && (saved || checkpoint_restored || wallpaper_restored))
    {
        static uint32_t reported_checkpoint;
        const uint32_t events = saved | (uint32_t(checkpoint_restored) << 2) | (uint32_t(wallpaper_restored) << 3) |
                                (uint32_t(opaque_wallpaper_restored) << 4);
        const auto fresh = events & ~__atomic_fetch_or(&reported_checkpoint, events, __ATOMIC_RELAXED);
        if (fresh & 1U)
            graphics_diagnostics_printf("gpu desktop paint: checkpoint saved\n");
        if (fresh & 2U)
            graphics_diagnostics_printf("gpu desktop paint: wallpaper saved\n");
        if (fresh & 4U)
            graphics_diagnostics_printf("gpu desktop paint: checkpoint blits=%u composites=%u device=%u\n",
                                        proof.checkpoint_blits, proof.composites, proof.device_commands);
        if (fresh & (8U | 16U))
            graphics_diagnostics_printf("gpu desktop paint: wallpaper blits=%u opaque=%u composites=%u device=%u\n",
                                        proof.wallpaper_blits, proof.opaque_wallpaper_blits, proof.composites,
                                        proof.device_commands);
    }
    if (result == 0 && commit && x1 < x2 && y1 < y2)
    {
        if (refresh_regions)
        {
            if (perf_session)
            {
                uint64_t pixels = 0;
                for (uint32_t i = 0; i < proof.writes.count; ++i)
                    pixels += g2d_damage_pixels(proof.writes.regions[i]);
                graphics_diagnostics_printf("GFXPERF PAINT_REGIONS session=%llu pid=%llu token=%llu "
                                            "rects=%u pixels=%llu device=%u\n",
                                            (unsigned long long)perf_session, (unsigned long long)state->owner->pid,
                                            (unsigned long long)token, proof.writes.count, (unsigned long long)pixels,
                                            proof.device_commands);
            }
            refresh_sheet_regions(sht_img, proof.writes.regions, proof.writes.count, bx, by, perf_session, token);
        }
        else if (traced_crop.width)
            refresh_sheet_regions(sht_img, &traced_crop, 1, bx, by, perf_session, token);
        else refresh_part_sheet(sht_img, bx + x1, by + y1, bx + x2, by + y2);
    }
    release_state(state);
    return result;
}

static int64_t set_paint_controls(uint64_t handle, uint64_t token, uint64_t address)
{
    PaintState *state = acquire_surface(token);
    if (!state) return -EBADF;
    if (!paint_batch_flush(state->fill_batch, paint_view(state)))
    {
        release_state(state);
        return -EIO;
    }
    int64_t result = -EINVAL;
    XPaintControls request = {};
    XPaintControl *items = NULL;
    PaintControls *prepared = NULL;
    page_directory_t *pagedir = xapi_current_pagedir();
    if (state->user_window != handle) result = -EBADF;
    else if (state->controls) result = -EBUSY;
    else if (!copy_from_user_pagedir(pagedir, &request, (void *)address, sizeof(request))) result = -EFAULT;
    else if (request.size == sizeof(request) && request.version == XPAINT_CONTROLS_VERSION &&
             !request.reserved && request.count <= XPAINT_MAX_CONTROLS)
    {
        size_t bytes = (size_t)request.count * sizeof(XPaintControl);
        items = bytes ? (XPaintControl *)malloc(bytes) : NULL;
        if (bytes && !items) result = -ENOMEM;
        else if (bytes && !copy_from_user_pagedir(pagedir, items, (void *)request.items, bytes)) result = -EFAULT;
        else
        {
            result = -EAGAIN;
            window_lifetime_lock();
            WINDOWLS *window = owned_window(handle, state->owner);
            spin_lock(&paint_lock);
            bool current = !state->retired && state->controls_generation == state->frame_controls_generation;
            spin_unlock(&paint_lock);
            if (window == state->window && window->w_sheet == state->source && current &&
                window->width == state->target_window.width && window->height == state->target_window.height &&
                window->w_sheet->buffer_generation == state->source_generation)
                result = prepare_paint_controls(window, &state->target, items, request.count, &prepared);
            window_lifetime_unlock();
            if (result == 0 && !render_paint_controls(prepared, items, request.count)) result = -ENOMEM;
            if (result == 0 && bytes && !copy_to_user_pagedir(pagedir, (void *)request.items, items, bytes))
                result = -EFAULT;
            if (result == 0)
            {
                state->controls = prepared;
                prepared = NULL;
                // Native drawing helpers do not mark a WINDOW_HANDLE dirty.
                // A caller may still select a smaller explicit damage region,
                // exactly as it can after ordinary surface drawing operations.
                WINDOW_HANDLE &drawing = state->target_handle;
                drawing.dirty = true;
                drawing.dirty_x1 = window_has_server_frame(&state->target_window) ? 12 : 0;
                drawing.dirty_y1 = window_has_server_frame(&state->target_window) ? 27 : 0;
                drawing.dirty_x2 = drawing.dirty_x1 + state->target_window.width;
                drawing.dirty_y2 = drawing.dirty_y1 + state->target_window.height;
            }
        }
    }
    destroy_paint_controls(prepared);
    free(items);
    release_state(state);
    return result;
}

static void mark_paint_dirty(PaintState *state, G2DRect damage)
{
    auto &target = state->target_handle;
    if (target.dirty)
        damage = g2d_damage_bounds(damage, {target.dirty_x1, target.dirty_y1,
                                            uint32_t(target.dirty_x2 - target.dirty_x1),
                                            uint32_t(target.dirty_y2 - target.dirty_y1)});
    target.dirty    = true;
    target.dirty_x1 = damage.x;
    target.dirty_y1 = damage.y;
    target.dirty_x2 = damage.x + int32_t(damage.width);
    target.dirty_y2 = damage.y + int32_t(damage.height);
}

static int64_t save_paint_checkpoint(PaintState *state, PaintCheckpointLayer layer)
{
    const uint64_t capabilities = g2d_driver_capabilities();
    if (!graphics_gpu_live_paint_enabled() || !(capabilities & G2D_CAP_BLIT)) return -EOPNOTSUPP;
    // The Peek capability also covers the validated opaque-alpha copy used
    // when tinting a wallpaper region. Plain copy-only devices keep the CPU path.
    constexpr uint64_t tint_capabilities = G2D_CAP_PEEK_MASK | G2D_CAP_COMPOSITE;
    if (layer == PAINT_CHECKPOINT_WALLPAPER && (capabilities & tint_capabilities) != tint_capabilities)
        return -EOPNOTSUPP;
    auto &pending = state->pending_checkpoints[layer];
    if (pending.surface) return -EBUSY;
    const auto target = paint_view(state);
    const uint64_t bytes = g2d_damage_pixels({0, 0, target.desc.width, target.desc.height}) * sizeof(SHEET_BUFFER);
    if (!reserve_checkpoint(layer, bytes)) return -ENOMEM;
    PaintCheckpoint checkpoint{nullptr, bytes};
    const auto status = paint_batch_save_checkpoint(&state->fill_batch, target, paint_client_rect(state),
                                                     &checkpoint.surface, graphics_gpu_nvidia_paint_enabled());
    if (status == G2D_OK)
    {
        pending = checkpoint;
        return 0;
    }
    release_checkpoint(layer, checkpoint);
    if (status == G2D_UNSUPPORTED) return -EOPNOTSUPP;
    return status == G2D_NO_MEMORY ? -ENOMEM : -EIO;
}

static int64_t restore_paint_checkpoint(PaintState *state, uint64_t address, PaintCheckpointLayer layer,
                                        G2DCopyMode mode)
{
    XPaintCheckpointRect request{};
    if (!copy_from_user_pagedir(xapi_current_pagedir(), &request, (void *)address, sizeof(request))) return -EFAULT;
    const auto client = paint_client_rect(state);
    const auto target = paint_view(state);
    G2DSurfaceDesc desc{};
    auto *checkpoint = state->checkpoints[layer].surface;
    if (layer == PAINT_CHECKPOINT_WALLPAPER && state->pending_checkpoints[layer].surface)
        checkpoint = state->pending_checkpoints[layer].surface; // Tint during the same full redraw.
    if (g2d_surface_describe(checkpoint, &desc) != G2D_OK ||
        desc.width != target.desc.width || desc.height != target.desc.height)
        return -ENODATA;
    if (request.x < 0 || request.y < 0 || !request.width || !request.height ||
        uint64_t(request.x) + request.width > client.width || uint64_t(request.y) + request.height > client.height)
        return -ERANGE;
    const G2DRect rect{client.x + request.x, client.y + request.y, request.width, request.height};
    if (!paint_batch_restore_checkpoint(&state->fill_batch, target, checkpoint, rect, layer, mode)) return -EIO;
    mark_paint_dirty(state, rect);
    return 0;
}

static int64_t paint_bitmap_over(PaintState *state, uint64_t address)
{
    if (paint_batch_failed(state->fill_batch)) return -EIO;
    XPaintBitmap bitmap{};
    auto *pagedir = xapi_current_pagedir();
    if (!copy_from_user_pagedir(pagedir, &bitmap, (void *)address, sizeof(bitmap))) return -EFAULT;
    if (bitmap.size != sizeof(bitmap) || bitmap.reserved) return -EINVAL;
    const auto client = paint_client_rect(state);
    if (bitmap.x < 0 || bitmap.y < 0 || !bitmap.width || !bitmap.height ||
        uint64_t(bitmap.x) + bitmap.width > client.width || uint64_t(bitmap.y) + bitmap.height > client.height)
        return -ERANGE;
    const uint64_t count = uint64_t(bitmap.width) * bitmap.height;
    if (count > XPAINT_BITMAP_MAX_BYTES / sizeof(SHEET_BUFFER)) return -E2BIG;
    const size_t bytes = size_t(count) * sizeof(SHEET_BUFFER);
    // The user memory can change before EndPaint. Own this copy for validation
    // and let the batch recorder keep its clipped snapshot until completion.
    if (!bitmap.pixels || bitmap.pixels > ~uint64_t(0) - bytes) return -EFAULT;
    void *pixels = malloc(bytes);
    if (!pixels) return -ENOMEM;
    int64_t result = -EFAULT;
    if (copy_from_user_pagedir(pagedir, pixels, (void *)bitmap.pixels, bytes))
    {
        G2DSurfaceView source{};
        result = -EIO;
        if (g2d_view_init_packed(&source, pixels, bitmap.width, bitmap.height, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK)
        {
            auto target = paint_view(state);
            const G2DRect rect{0, 0, bitmap.width, bitmap.height};
            const int32_t x = client.x + bitmap.x, y = client.y + bitmap.y;
            const bool keep_bitmap = state->target_window.type == XWIN_DESKTOP && graphics_gpu_live_paint_enabled();
            bool drawn = paint_batch_image(&state->fill_batch, target, x, y, source, rect,
                                           G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, true, keep_bitmap);
            if (!drawn && paint_batch_flush(state->fill_batch, target))
                drawn = g2d_composite(&target, x, y, &source, &rect, G2D_BLEND_SOURCE_OVER) == G2D_OK;
            if (drawn)
            {
                mark_paint_dirty(state, {x, y, bitmap.width, bitmap.height});
                result = 0;
            }
        }
    }
    free(pixels);
    return result;
}

int64_t window_paint_control(uint64_t operation, uint64_t handle, uint64_t first, uint64_t second)
{
    if (operation == XPAINT_BEGIN) return begin_paint(handle, first, second);
    if (operation == XPAINT_CONTROLS) return set_paint_controls(handle, first, second);
    if (operation == XPAINT_COMMIT || operation == XPAINT_CANCEL)
        return finish_paint(handle, first, operation == XPAINT_COMMIT);
    if (operation >= XPAINT_BITMAP_OVER && operation <= XPAINT_RESTORE_OPAQUE_WALLPAPER)
    {
        PaintState *state = acquire_surface(first);
        if (!state) return -EBADF;
        int64_t result = -EBADF;
        if (state->user_window == handle)
        {
            const bool wallpaper = operation >= XPAINT_SAVE_WALLPAPER;
            const auto layer = wallpaper ? PAINT_CHECKPOINT_WALLPAPER : PAINT_CHECKPOINT_SCENE;
            if (wallpaper && state->target_window.type != XWIN_DESKTOP) result = -EOPNOTSUPP;
            else if (operation == XPAINT_BITMAP_OVER) result = paint_bitmap_over(state, second);
            else if (operation == XPAINT_SAVE_CHECKPOINT || operation == XPAINT_SAVE_WALLPAPER)
                result = save_paint_checkpoint(state, layer);
            else
            {
                const auto mode = operation == XPAINT_RESTORE_OPAQUE_WALLPAPER ? G2D_COPY_RGB_OPAQUE : G2D_COPY_RGBA;
                result = restore_paint_checkpoint(state, second, layer, mode);
            }
        }
        release_state(state);
        return result;
    }
    return -EINVAL;
}

static void forget_states(WINDOWLS *window, pcb_t process)
{
    PaintState *removed = NULL;
    spin_lock(&paint_lock);
    PaintState **link = &paint_states;
    while (*link)
    {
        PaintState *state = *link;
        if ((window && state->window == window) || (process && state->owner == process))
        {
            *link = state->next;
            state->retired = true;
            state->next = removed;
            removed = state;
        }
        else link = &state->next;
    }
    spin_unlock(&paint_lock);
    while (removed)
    {
        PaintState *state = removed;
        removed = state->next;
        release_state(state); // Outstanding draw calls retain their own references.
    }
}

void window_paint_forget_window(WINDOWLS *window)
{
    if (window)
    {
        window_paint_drop_live_spare(window->w_sheet);
        unregister_dropdowns(window->w_sheet);
    }
    forget_states(window, NULL);
}
void window_paint_process_exit(pcb_t process) { forget_states(NULL, process); }
