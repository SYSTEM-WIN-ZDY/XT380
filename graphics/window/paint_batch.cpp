#include <graphics/accel2d_damage.h>
#include <graphics/accel2d_device_frame.h>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_image.h>
#include <graphics/gpu_platform.h>
#include <graphics/rect_partition.h>
#include <graphics/window/paint_batch.h>
#include <krlibc.h>
#include <mm/alloc/alloc.h>
#include <proto.hpp>

extern "C" G2DStatus g2d_surface_create_device_target(const G2DSurfaceDesc *, G2DSurface **)
    __attribute__((weak));

namespace {
struct PaintBitmap
{
    G2DSurface *surface;
    uint64_t    bytes;
    uint64_t    used;
};

constexpr uint64_t maximum_bitmap_bytes = 128 * 1024;
constexpr uint64_t bitmap_cache_budget = 8 * 1024 * 1024;
uint64_t           bitmap_cache_bytes;
} // namespace

struct PaintBatch
{
    G2DSurface *surface;
    G2DSurface *seed;
    G2DSurface *checkpoint_sources[PAINT_CHECKPOINT_COUNT]; // Borrowed from the recorded restores.
    G2DRect     seed_source;
    G2DRect     seed_destination;
    bool        resized_seed;
    bool        failed;
    bool        saved_prefix;
    G2DCommand  inline_commands[G2D_MAX_COMMANDS];
    G2DCommand  resident_commands[G2D_MAX_COMMANDS];
    G2DCommand *extra_commands;
    uint32_t    command_capacity;
    uint32_t    count;
    uint64_t    pixels;
    uint64_t    source_bytes;
    G2DRect     damage;
    uint64_t    bitmap_clock;
    PaintBitmap bitmaps[16];

    G2DCommand *commands() { return extra_commands ? extra_commands : inline_commands; }
    bool is_checkpoint_source(const G2DSurface *source) const
    {
        return source && (source == checkpoint_sources[PAINT_CHECKPOINT_SCENE] ||
                          source == checkpoint_sources[PAINT_CHECKPOINT_WALLPAPER]);
    }
    bool keeps_bitmap(const G2DSurface *source) const
    {
        if (!bitmap_clock) return false;
        for (const auto &bitmap : bitmaps)
            if (bitmap.surface == source) return true;
        return false;
    }
};

namespace {
// Small widget fills should not upload/read back a complete window just to
// change a few pixels. This only selects execution policy, never pixel output.
constexpr uint64_t minimum_device_pixels = 16384;
constexpr uint64_t maximum_surface_bytes = 64ULL * 1024 * 1024;
// Bound deferred command memory per window. The existing checkpoint path
// handles larger transactions or an unsuccessful allocation.
constexpr uint32_t maximum_recorded_commands = 16 * G2D_MAX_COMMANDS;
// Bound the extra CPU copy per submission. The packed strips fit in one
// NVIDIA staging transfer each, including with the compact DMA buffer.
constexpr uint32_t bitmap_upload_budget_pixels = 256 * 1024 / 4;
constexpr uint32_t bitmap_upload_max_extent = 8192;
uint32_t           reported_device_batches;
uint32_t           reported_resident_batches;
uint32_t           reported_split_batches;
uint32_t           reported_resident_failures;
uint32_t           reported_resized_seed;
constexpr uint32_t resized_seed_slots = 5; // Four strips and the retained overlap.

void report_resident_failure(G2DStatus status, bool submitted, bool seeded, uint32_t count)
{
    const uint32_t index = status < G2D_OK && status >= G2D_BAD_CONTEXT ? uint32_t(-status) : 0U;
    const uint32_t bit   = 1U << (index + (submitted ? 10U : 0U));
    if (!(__atomic_fetch_or(&reported_resident_failures, bit, __ATOMIC_RELAXED) & bit))
        write_serial_fmt("gpu paint: resident rejected step=%s status=%d commands=%u seed=%u\n",
                         submitted ? "completion" : "submit", int(status), count, uint32_t(seeded));
}

bool ensure_surface(PaintBatch *batch, const G2DSurfaceView &target)
{
    G2DSurfaceDesc desc{};
    if (g2d_surface_describe(batch->surface, &desc) != G2D_OK || desc.width != target.desc.width ||
        desc.height != target.desc.height || desc.format != target.desc.format ||
        desc.alpha_mode != target.desc.alpha_mode)
    {
        desc                    = target.desc;
        desc.stride_bytes       = uint64_t(desc.width) * 4;
        G2DSurface *replacement = nullptr;
        if (desc.stride_bytes * desc.height > maximum_surface_bytes ||
            g2d_surface_create(&desc, &replacement) != G2D_OK)
            return false;
        g2d_surface_release(batch->surface);
        batch->surface = replacement;
    }
    return true;
}

bool materialize_seed(PaintBatch *batch, const G2DSurfaceView &target)
{
    if (batch->failed) return false;
    if (!batch->seed) return true;
    if (!target.pixels || !g2d_damage_valid(batch->seed_destination, target.desc))
    {
        batch->failed = true;
        return false;
    }
    G2DStatus     status = g2d_readback_image(batch->seed);
    G2DSurfaceMap map{};
    if (status == G2D_OK) status = g2d_cpu_wait_begin(batch->seed, G2D_ACCESS_READ, &map, G2D_DEVICE_TIMEOUT_NS);
    if (status == G2D_OK)
    {
        const G2DRect &source = batch->seed_source, &destination = batch->seed_destination;
        for (uint32_t y = 0; y < destination.height; ++y)
        {
            memcpy(static_cast<uint8_t *>(target.pixels) + (uint64_t(destination.y) + y) * target.desc.stride_bytes +
                       uint32_t(destination.x) * 4,
                   static_cast<const uint8_t *>(map.view.pixels) + (uint64_t(source.y) + y) * map.view.desc.stride_bytes +
                       uint32_t(source.x) * 4,
                   size_t(source.width) * 4);
        }
        status = g2d_cpu_end(&map, nullptr);
    }
    if (status != G2D_OK)
    {
        batch->failed = true;
        return false;
    }
    g2d_surface_release(batch->seed);
    batch->seed = nullptr;
    batch->resized_seed = false;
    batch->saved_prefix = false;
    return true;
}

bool prepare_surface(PaintBatch *batch, const G2DSurfaceView &target)
{
    if (!ensure_surface(batch, target)) return false;
    G2DSurfaceMap map{};
    if (g2d_cpu_begin(batch->surface, G2D_ACCESS_WRITE, &map) != G2D_OK) return false;
    for (uint32_t y = 0; y < target.desc.height; ++y)
        memcpy(static_cast<uint8_t *>(map.view.pixels) + y * map.view.desc.stride_bytes,
               static_cast<const uint8_t *>(target.pixels) + y * target.desc.stride_bytes,
               size_t(target.desc.width) * 4);
    return g2d_cpu_end(&map, nullptr) == G2D_OK;
}

bool execute_device_batch(PaintBatch *batch, const G2DSurfaceView &target)
{
    if (batch->count > G2D_MAX_COMMANDS || batch->pixels < minimum_device_pixels || !g2d_driver_capabilities() ||
        !prepare_surface(batch, target))
        return false;
    auto *commands = batch->commands();
    for (uint32_t i = 0; i < batch->count; ++i)
        commands[i].dst = batch->surface;
    G2DFence *fence  = nullptr;
    G2DStatus status = g2d_submit_frame(commands, batch->count, nullptr, 0, &fence);
    if (status != G2D_OK) return false;
    // A wait timeout is not completion. Keep the surface and fence pinned
    // through device quiesce/recovery before exposing or replaying any pixels.
    while ((status = g2d_fence_poll(fence)) == G2D_PENDING)
        g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS);
    G2DFenceInfo completion{};
    g2d_fence_info(fence, &completion);
    g2d_fence_release(fence);
    if (status != G2D_OK) return false;

    G2DSurfaceMap map{};
    if (g2d_cpu_begin(batch->surface, G2D_ACCESS_READ, &map) != G2D_OK) return false;
    // Copy the damage union once, even if all commands cover the same window.
    // Pixels between fills came from the unchanged checkpoint and remain exact.
    const G2DRect &rect = batch->damage;
    for (uint32_t y = 0; y < rect.height; ++y)
    {
        const uint64_t row = uint32_t(rect.y) + y;
        memcpy(static_cast<uint8_t *>(target.pixels) + row * target.desc.stride_bytes + uint32_t(rect.x) * 4,
               static_cast<const uint8_t *>(map.view.pixels) + row * map.view.desc.stride_bytes + uint32_t(rect.x) * 4,
               size_t(rect.width) * 4);
    }
    g2d_cpu_end(&map, nullptr);
    uint32_t kinds = 0, counts[3]{};
    for (uint32_t i = 0; i < batch->count; ++i)
    {
        const uint32_t index = commands[i].type - G2D_OP_FILL;
        ++counts[index];
        kinds |= 1U << index;
    }
    const uint32_t report = 1U << kinds;
    if (completion.device_commands && !(__atomic_fetch_or(&reported_device_batches, report, __ATOMIC_RELAXED) & report))
        write_serial_fmt(
            "gpu paint: batch commands=%u fills=%u blits=%u composites=%u device_commands=%u cpu_commands=%u\n",
            completion.command_count, counts[0], counts[1], counts[2], completion.device_commands,
            completion.cpu_commands);
    return true;
}

bool prepare_batch(PaintBatch **batch, const G2DSurfaceView &target, uint32_t additional, bool allow_multiple)
{
    if (!*batch)
    {
        *batch = static_cast<PaintBatch *>(calloc(1, sizeof(PaintBatch)));
        if (!*batch) return false;
    }
    auto &paint = **batch;
    if (paint.failed) return false;
    const uint32_t required = paint.count + additional;
    if (!allow_multiple)
    {
        const uint32_t reserved = paint.resized_seed ? resized_seed_slots : 1;
        return required + reserved <= G2D_MAX_COMMANDS || paint_batch_flush(&paint, target);
    }

    const uint32_t capacity = paint.extra_commands ? paint.command_capacity : G2D_MAX_COMMANDS;
    if (required <= capacity) return true;
    if (required > maximum_recorded_commands) return paint_batch_flush(&paint, target);
    // Each call adds fewer than G2D_MAX_COMMANDS entries, so doubling fits.
    const uint32_t next = capacity * 2;
    auto *commands = static_cast<G2DCommand *>(malloc(size_t(next) * sizeof(G2DCommand)));
    if (!commands) return paint_batch_flush(&paint, target);
    memcpy(commands, paint.commands(), size_t(paint.count) * sizeof(*commands));
    free(paint.extra_commands);
    paint.extra_commands   = commands;
    paint.command_capacity = next;
    return true;
}

void record_damage(PaintBatch *batch, const G2DRect &rect)
{
    G2DRect &damage = batch->damage;
    if (batch->count == 1)
        damage = rect;
    else
    {
        const int32_t  left   = damage.x < rect.x ? damage.x : rect.x;
        const int32_t  top    = damage.y < rect.y ? damage.y : rect.y;
        const uint32_t right  = uint32_t(damage.x) + damage.width > uint32_t(rect.x) + rect.width
                                    ? uint32_t(damage.x) + damage.width
                                    : uint32_t(rect.x) + rect.width;
        const uint32_t bottom = uint32_t(damage.y) + damage.height > uint32_t(rect.y) + rect.height
                                    ? uint32_t(damage.y) + damage.height
                                    : uint32_t(rect.y) + rect.height;
        damage                = {left, top, right - uint32_t(left), bottom - uint32_t(top)};
    }
    batch->pixels += uint64_t(rect.width) * rect.height;
}

bool clip_image(const G2DSurfaceView &target, const G2DSurfaceView &source, G2DRect *rect, int32_t *x, int32_t *y)
{
    // Match synchronous G2D clipping using widened coordinates, including
    // signed origins and source rectangles extending beyond the source view.
    int64_t       left = 0, top = 0, right = rect->width, bottom = rect->height;
    const int64_t sx = rect->x, sy = rect->y, dx = *x, dy = *y;
    if (sx < 0) left = -sx;
    if (dx < 0 && -dx > left) left = -dx;
    if (sy < 0) top = -sy;
    if (dy < 0 && -dy > top) top = -dy;
    if (int64_t(source.desc.width) - sx < right) right = int64_t(source.desc.width) - sx;
    if (int64_t(target.desc.width) - dx < right) right = int64_t(target.desc.width) - dx;
    if (int64_t(source.desc.height) - sy < bottom) bottom = int64_t(source.desc.height) - sy;
    if (int64_t(target.desc.height) - dy < bottom) bottom = int64_t(target.desc.height) - dy;
    if (right <= left || bottom <= top) return false;
    *rect = {int32_t(sx + left), int32_t(sy + top), uint32_t(right - left), uint32_t(bottom - top)};
    *x    = int32_t(dx + left);
    *y    = int32_t(dy + top);
    return true;
}

bool clip_publication(G2DCommand *command, const G2DRect &publication)
{
    const bool    fill   = command->type == G2D_OP_FILL;
    const int64_t x      = fill ? command->rect.x : command->dst_x;
    const int64_t y      = fill ? command->rect.y : command->dst_y;
    const int64_t left   = x > publication.x ? x : publication.x;
    const int64_t top    = y > publication.y ? y : publication.y;
    const int64_t right  = x + command->rect.width < int64_t(publication.x) + publication.width
                               ? x + command->rect.width
                               : int64_t(publication.x) + publication.width;
    const int64_t bottom = y + command->rect.height < int64_t(publication.y) + publication.height
                               ? y + command->rect.height
                               : int64_t(publication.y) + publication.height;
    if (left >= right || top >= bottom) return false;
    if (fill)
        command->rect = {int32_t(left), int32_t(top), uint32_t(right - left), uint32_t(bottom - top)};
    else
    {
        // The recorder already owns a clipped, independent source snapshot.
        // Moving the destination edge must move that source edge by the same
        // amount, including for exact integer alpha-composite operations.
        command->rect.x      += int32_t(left - x);
        command->rect.y      += int32_t(top - y);
        command->rect.width   = uint32_t(right - left);
        command->rect.height  = uint32_t(bottom - top);
        command->dst_x        = int32_t(left);
        command->dst_y        = int32_t(top);
    }
    return true;
}
struct BitmapLayout
{
    uint32_t format{}, alpha_mode{};
};

struct BitmapStrip
{
    uint32_t width{}, height{}, count{};
    uint32_t entries[G2D_MAX_COMMANDS];
};

BitmapStrip plan_bitmap_strip(const G2DCommand *commands, const BitmapLayout *layouts, uint32_t first, uint32_t end,
                              uint32_t remaining_pixels, bool horizontal)
{
    const G2DRect &initial = commands[first].rect;
    const uint32_t shared_extent = horizontal ? initial.height : initial.width;
    BitmapStrip strip{};
    if (!shared_extent || shared_extent > bitmap_upload_max_extent) return strip;
    const uint32_t limit = remaining_pixels / shared_extent;
    const uint32_t max_length = limit < bitmap_upload_max_extent ? limit : bitmap_upload_max_extent;
    if ((horizontal ? initial.width : initial.height) > max_length) return strip;
    uint32_t length = 0;
    for (uint32_t index = first; index < end; ++index)
    {
        if (layouts[index].format != layouts[first].format || layouts[index].alpha_mode != layouts[first].alpha_mode)
            continue;
        const G2DRect &rect = commands[index].rect;
        const uint32_t extent = horizontal ? rect.height : rect.width;
        const uint32_t run = horizontal ? rect.width : rect.height;
        if (extent != shared_extent || run > max_length - length) continue;
        strip.entries[strip.count++] = index;
        length += run;
    }
    strip.width = horizontal ? length : shared_extent;
    strip.height = horizontal ? shared_extent : length;
    return strip;
}

G2DSurface *make_bitmap_strip(const G2DCommand *commands, const BitmapStrip &strip, BitmapLayout layout,
                              bool horizontal)
{
    const G2DSurfaceDesc desc{strip.width, strip.height, uint64_t(strip.width) * 4, layout.format, layout.alpha_mode};
    G2DSurface *surface = nullptr;
    if (g2d_surface_create(&desc, &surface) != G2D_OK) return nullptr;
    G2DSurfaceMap write{};
    bool ready = g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &write) == G2D_OK;
    if (ready)
    {
        int32_t offset = 0;
        for (uint32_t member = 0; member < strip.count && ready; ++member)
        {
            const auto &command = commands[strip.entries[member]];
            G2DSurfaceMap read{};
            if (g2d_cpu_begin(command.src, G2D_ACCESS_READ, &read) != G2D_OK)
            {
                ready = false;
                break;
            }
            const auto copied = g2d_blit(&write.view, horizontal ? offset : 0, horizontal ? 0 : offset, &read.view,
                                         &command.rect, G2D_COPY_RGBA, 0);
            const auto closed = g2d_cpu_end(&read, nullptr);
            ready = copied == G2D_OK && closed == G2D_OK;
            offset += horizontal ? command.rect.width : command.rect.height;
        }
        ready = g2d_cpu_end(&write, nullptr) == G2D_OK && ready;
    }
    if (ready) return surface;
    g2d_surface_release(surface);
    return nullptr;
}

struct BitmapUploads
{
    G2DSurface *surfaces[G2D_MAX_COMMANDS / 2];
    uint32_t count{};
    ~BitmapUploads()
    {
        for (uint32_t i = 0; i < count; ++i)
            g2d_surface_release(surfaces[i]);
    }
};

void merge_bitmap_uploads(G2DCommand *commands, uint32_t first, uint32_t end, BitmapUploads &uploads,
                          const PaintBatch &paint)
{
    if (end - first < 2) return;
    BitmapLayout layouts[G2D_MAX_COMMANDS]{};
    // Pack transient CPU uploads. A retained bitmap must keep its own device
    // surface across commits, including on its first upload.
    for (uint32_t index = first; index < end; ++index)
    {
        G2DSurfaceDesc desc{};
        if (commands[index].src && !paint.is_checkpoint_source(commands[index].src) &&
            !paint.keeps_bitmap(commands[index].src) &&
            g2d_surface_describe(commands[index].src, &desc) == G2D_OK)
            layouts[index] = {desc.format, desc.alpha_mode};
    }
    uint32_t remaining = bitmap_upload_budget_pixels;
    for (uint32_t index = first; index + 1 < end && remaining; ++index)
    {
        if (!layouts[index].format) continue;
        const auto row = plan_bitmap_strip(commands, layouts, index, end, remaining, true);
        const auto column = plan_bitmap_strip(commands, layouts, index, end, remaining, false);
        const bool horizontal = row.count >= column.count;
        const auto &strip = horizontal ? row : column;
        if (strip.count < 2) continue;
        auto *surface = make_bitmap_strip(commands, strip, layouts[index], horizontal);
        if (!surface) break;
        uploads.surfaces[uploads.count++] = surface;
        remaining -= strip.width * strip.height;

        // The fence sees the shared upload. The original recorder still owns
        // each snapshot and can replay the transaction after a device failure.
        int32_t offset = 0;
        for (uint32_t member = 0; member < strip.count; ++member)
        {
            const uint32_t entry = strip.entries[member];
            auto &command = commands[entry];
            command.src = surface;
            command.rect.x = horizontal ? offset : 0;
            command.rect.y = horizontal ? 0 : offset;
            offset += horizontal ? command.rect.width : command.rect.height;
            layouts[entry] = {};
        }
    }
}

bool set_seed(PaintBatch **batch, G2DSurface *surface, const G2DRect &source, const G2DRect &destination, bool resized)
{
    G2DSurfaceDesc desc{};
    if (!batch || g2d_surface_describe(surface, &desc) != G2D_OK || !g2d_damage_valid(source, desc) ||
        desc.format != G2D_RGBA8888 || destination.x < 0 || destination.y < 0 ||
        destination.width != source.width || destination.height != source.height ||
        (resized && desc.alpha_mode != G2D_ALPHA_STRAIGHT))
        return false;
    if (!*batch) *batch = static_cast<PaintBatch *>(calloc(1, sizeof(PaintBatch)));
    if (!*batch || (*batch)->count || (*batch)->seed || (*batch)->failed) return false;
    g2d_surface_retain(surface);
    (*batch)->seed              = surface;
    (*batch)->seed_source       = source;
    (*batch)->seed_destination = destination;
    (*batch)->resized_seed      = resized;
    return true;
}

struct PaintSubmission
{
    uint32_t batches{}, commands{}, device_commands{}, cpu_commands{};
    bool     observed{true};
};

G2DStatus submit_resident_commands(const G2DCommand *commands, uint32_t count, bool seeded, PaintSubmission &result)
{
    G2DFence      *fence   = nullptr;
    const uint64_t started = gpu_now_ns();
    G2DStatus      status;
    for (;;)
    {
        status = g2d_submit_device_frame(commands, count, nullptr, 0, &fence);
        if (status != G2D_BUSY) break;
        // BUSY has accepted no work. Retry while the worker owns admission.
        const uint64_t elapsed = gpu_now_ns() - started;
        if (elapsed >= G2D_DEVICE_TIMEOUT_NS) break;
        const uint64_t remaining = G2D_DEVICE_TIMEOUT_NS - elapsed;
        gpu_sleep_ns(remaining < 1000000ULL ? remaining : 1000000ULL);
    }
    if (status != G2D_OK)
    {
        report_resident_failure(status, false, seeded, count);
        return status;
    }
    while ((status = g2d_fence_poll(fence)) == G2D_PENDING)
        g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS);
    G2DFenceInfo completion{};
    const bool observed = g2d_fence_info(fence, &completion) == G2D_OK && completion.command_count == count;
    g2d_fence_release(fence);
    if (status != G2D_OK)
    {
        report_resident_failure(status, true, seeded, count);
        return status;
    }
    ++result.batches;
    result.commands += count;
    result.device_commands += completion.device_commands;
    result.cpu_commands += completion.cpu_commands;
    result.observed &= observed;
    return G2D_OK;
}
} // namespace

static G2DSurface *find_bitmap(PaintBatch *paint, const G2DSurfaceView &source, const G2DRect &rect)
{
    const auto *pixels = static_cast<const uint8_t *>(source.pixels) +
                         uint64_t(rect.y) * source.desc.stride_bytes + uint64_t(rect.x) * 4;
    const size_t row_bytes = size_t(rect.width) * 4;
    for (auto &bitmap : paint->bitmaps)
    {
        G2DSurfaceDesc desc{};
        if (!bitmap.surface || g2d_surface_describe(bitmap.surface, &desc) != G2D_OK ||
            desc.width != rect.width || desc.height != rect.height || desc.format != source.desc.format ||
            desc.alpha_mode != source.desc.alpha_mode)
            continue;
        G2DSurfaceMap map{};
        if (g2d_cpu_begin(bitmap.surface, G2D_ACCESS_READ, &map) != G2D_OK) continue;
        const auto *cached = static_cast<const uint8_t *>(map.view.pixels);
        uint32_t row = 0;
        for (; row < rect.height; ++row)
            if (memcmp(pixels + row * source.desc.stride_bytes, cached + row * map.view.desc.stride_bytes, row_bytes))
                break;
        if (g2d_cpu_end(&map, nullptr) != G2D_OK || row != rect.height) continue;
        bitmap.used = ++paint->bitmap_clock;
        g2d_surface_retain(bitmap.surface);
        return bitmap.surface;
    }
    return nullptr;
}

static void remember_bitmap(PaintBatch *paint, G2DSurface *surface, uint64_t bytes)
{
    // Unused slots have age zero. Active commands own separate references,
    // so replacing a slot never changes a source already in flight.
    auto *slot = &paint->bitmaps[0];
    for (auto &bitmap : paint->bitmaps)
        if (bitmap.used < slot->used) slot = &bitmap;
    if (bytes > slot->bytes)
    {
        const uint64_t extra = bytes - slot->bytes;
        uint64_t used = __atomic_load_n(&bitmap_cache_bytes, __ATOMIC_RELAXED);
        do
        {
            if (used > bitmap_cache_budget - extra) return;
        } while (!__atomic_compare_exchange_n(&bitmap_cache_bytes, &used, used + extra, true,
                                               __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    }
    else
        __atomic_fetch_sub(&bitmap_cache_bytes, slot->bytes - bytes, __ATOMIC_RELAXED);
    auto *retired = slot->surface;
    g2d_surface_retain(surface);
    *slot = {surface, bytes, ++paint->bitmap_clock};
    g2d_surface_release(retired);
}

G2DSurface *paint_batch_snapshot_pixels(const G2DSurfaceView &source, const G2DRect &rect)
{
    G2DSurfaceDesc desc{rect.width, rect.height, uint64_t(rect.width) * 4, source.desc.format, source.desc.alpha_mode};
    G2DSurface    *snapshot = nullptr;
    G2DSurfaceMap  map{};
    G2DStatus      status = g2d_surface_create(&desc, &snapshot);
    if (status == G2D_OK) status = g2d_cpu_begin(snapshot, G2D_ACCESS_WRITE, &map);
    if (status == G2D_OK)
    {
        status                = g2d_blit(&map.view, 0, 0, &source, &rect, G2D_COPY_RGBA, 0);
        const G2DStatus ended = g2d_cpu_end(&map, nullptr);
        if (status == G2D_OK) status = ended;
    }
    if (status == G2D_OK) return snapshot;
    g2d_surface_release(snapshot);
    return nullptr;
}

bool paint_batch_seed(PaintBatch **batch, G2DSurface *surface, const G2DRect &client)
{
    return set_seed(batch, surface, client, client, false);
}

bool paint_batch_seed_resized(PaintBatch **batch, G2DSurface *surface, const G2DRect &source,
                              const G2DRect &destination)
{
    return (g2d_driver_capabilities() & G2D_CAP_BLIT) && set_seed(batch, surface, source, destination, true);
}

bool paint_batch_can_start_live(const G2DRect &canvas)
{
    const uint64_t pixels = uint64_t(canvas.width) * canvas.height;
    return g2d_surface_create_device_target && pixels >= minimum_device_pixels && pixels <= maximum_surface_bytes / 4;
}

static G2DRect live_damage_in_canvas(const G2DRect &canvas, const G2DOperation &operation)
{
    const auto pixels = live_paint_destination(operation);
    const int64_t x   = int64_t(pixels.x) - canvas.x, y = int64_t(pixels.y) - canvas.y;
    if (x < 0 || y < 0 || x + pixels.width > canvas.width || y + pixels.height > canvas.height ||
        !pixels.width || !pixels.height)
        return {};
    return {int32_t(x), int32_t(y), pixels.width, pixels.height};
}

struct LiveSeedPlan
{
    G2DRect regions[4];
    uint32_t copies;
    uint64_t pixels;

    uint64_t cost() const
    {
        // Avoid extra device commands for a few saved pixels in a small patch.
        constexpr uint64_t minimum_saved_pixels_per_copy = 512;
        return pixels + uint64_t(copies) * minimum_saved_pixels_per_copy;
    }
};

static LiveSeedPlan plan_live_seed(const G2DRect &bounds, const G2DRect &overwrite)
{
    const uint64_t total = g2d_damage_pixels(bounds);
    const LiveSeedPlan complete{{bounds}, 1, total};
    const G2DRect replaced = gpu::intersect_rectangles(bounds, overwrite);
    if (!replaced.width) return complete;

    LiveSeedPlan partial{};
    gpu::rectangle_strips(bounds, replaced, partial.regions);
    for (const auto &strip : partial.regions) partial.copies += strip.width && strip.height;
    partial.pixels = total - g2d_damage_pixels(replaced);
    // A one-strip copy adds no commands. Multiple strips earn their command
    // overhead only for a substantial overwrite.
    if (partial.copies <= 1 || ((total - partial.pixels) * 4 >= total && partial.cost() <= complete.cost()))
        return partial;
    return complete;
}

static bool paint_replaces_pixels(uint32_t type, uint32_t mode)
{
    return type == G2D_OP_FILL ||
           (type == G2D_OP_BLIT && (mode == G2D_COPY_RGBA || mode == G2D_COPY_RGB_ZERO_ALPHA ||
                                    mode == G2D_COPY_RGB_OPAQUE));
}

G2DRect live_paint_overwrite(const G2DOperation &op)
{
    return paint_replaces_pixels(op.type, op.mode) ? live_paint_destination(op) : G2DRect{};
}

static bool live_paint_separated_backing(const G2DRect &canvas, const G2DRect &seed, const G2DRect &overwrite,
                                        G2DRect (&regions)[4])
{
    // Keep the existing copy count for thin edges such as rectangle outlines.
    if (!paint_batch_can_start_live(overwrite) || gpu::intersect_rectangles(seed, overwrite).width) return false;
    const G2DRect bounds = g2d_damage_bounds(seed, overwrite);
    if (bounds.x != canvas.x || bounds.y != canvas.y || bounds.width != canvas.width || bounds.height != canvas.height)
        return false;

    // Partition along the axis that separates the two rectangles.
    const bool vertical = int64_t(seed.x) < int64_t(overwrite.x) + overwrite.width &&
                          int64_t(overwrite.x) < int64_t(seed.x) + seed.width;
    const auto orient = [vertical](const G2DRect &rect) {
        return vertical ? G2DRect{rect.y, rect.x, rect.height, rect.width} : rect;
    };
    const G2DRect area = orient(canvas), a = orient(seed), b = orient(overwrite);
    const G2DRect &left = a.x < b.x ? a : b;
    const G2DRect &right = a.x < b.x ? b : a;
    const int32_t left_edge = left.x + int32_t(left.width);
    const int32_t left_bottom = left.y + int32_t(left.height), right_bottom = right.y + int32_t(right.height);
    const int32_t bottom = area.y + int32_t(area.height);
    const G2DRect strips[] = {
        {left.x, area.y, left.width, uint32_t(left.y - area.y)},
        {left.x, left_bottom, left.width, uint32_t(bottom - left_bottom)},
        {left_edge, area.y, uint32_t(right.x - left_edge), area.height},
        {right.x, area.y, right.width, uint32_t(right.y - area.y)},
        {right.x, right_bottom, right.width, uint32_t(bottom - right_bottom)},
    };
    // The tight bounds touch both the top and bottom of the two rectangles,
    // leaving at most three nonempty strips.
    uint32_t used = 0;
    for (const auto &strip : strips)
        if (strip.width && strip.height) regions[used++] = orient(strip);
    while (used < 4) regions[used++] = {};
    return true;
}

void live_paint_backing_regions(const G2DRect &canvas, const G2DRect &seed, const G2DRect &overwrite,
                                G2DRect (&regions)[4])
{
    if (live_paint_separated_backing(canvas, seed, overwrite, regions)) return;
    gpu::rectangle_strips(canvas, seed, regions);
    for (auto &strip : regions)
    {
        // Upload one contiguous strip even if the draw replaces part of it.
        // A wholly replaced strip needs no allocation or device command.
        const auto replaced = gpu::intersect_rectangles(strip, overwrite);
        if (g2d_damage_pixels(replaced) == g2d_damage_pixels(strip)) strip = {};
    }
}

static bool paint_reuse_matches(const PaintSurfaceReuse *reuse, G2DSurface *seed, const G2DSurfaceDesc &target)
{
    G2DSurfaceDesc previous{};
    return reuse && reuse->target != seed && g2d_damage_valid(reuse->difference, target) &&
           g2d_surface_describe(reuse->target, &previous) == G2D_OK &&
           previous.width == target.width && previous.height == target.height &&
           previous.stride_bytes == target.stride_bytes && previous.format == target.format &&
           previous.alpha_mode == target.alpha_mode;
}

G2DStatus paint_batch_complete_live(const G2DRect &canvas, G2DSurface *seed, const G2DRect &seed_rect,
                                    const G2DOperation *ops, uint32_t count, G2DSurface **surface,
                                    LivePaintCompletion *proof, const PaintSurfaceReuse *reuse,
                                    const G2DRect *seed_placement, const LivePaintBacking *backing)
{
    if (proof) *proof = {};
    if (!surface) return G2D_INVALID;
    *surface = nullptr;
    // Older kernels can still load the module and draw through the CPU owner.
    if (!g2d_surface_create_device_target) return G2D_UNSUPPORTED;
    if (!ops || !count || count > max_live_paint_ops || !canvas.width || !canvas.height ||
        uint64_t(canvas.width) * canvas.height > maximum_surface_bytes / 4)
        return G2D_INVALID;

    const G2DSurfaceDesc desc{canvas.width, canvas.height, uint64_t(canvas.width) * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const G2DRect preserved = seed_placement ? *seed_placement : G2DRect{0, 0, canvas.width, canvas.height};
    if (seed_placement && (!seed || !g2d_damage_valid(preserved, desc))) return G2D_INVALID;
    if (backing && !seed_placement) return G2D_INVALID;
    if (seed)
    {
        G2DSurfaceDesc source{};
        if (g2d_surface_describe(seed, &source) != G2D_OK || !g2d_damage_valid(seed_rect, source) ||
            seed_rect.width != preserved.width || seed_rect.height != preserved.height)
            return G2D_INVALID;
    }

    // A blend or alpha-tested copy still reads the original destination.
    const G2DRect overwrite = live_paint_overwrite(ops[0]).width ? live_damage_in_canvas(canvas, ops[0]) : G2DRect{};
    const bool overwrites_canvas = overwrite.width == canvas.width && overwrite.height == canvas.height;
    G2DRect missing[4]{};
    if (seed_placement)
    {
        live_paint_backing_regions({0, 0, canvas.width, canvas.height}, preserved, overwrite, missing);
        for (uint32_t i = 0; i < 4; ++i)
        {
            const auto &strip = missing[i];
            if (!strip.width) continue;
            G2DSurfaceDesc source{};
            if (!backing || g2d_surface_describe(backing->strips[i], &source) != G2D_OK ||
                source.width != strip.width || source.height != strip.height ||
                source.format != desc.format || source.alpha_mode != desc.alpha_mode)
                return G2D_INVALID;
        }
    }
    const bool reuse_target = !seed_placement && (seed || overwrites_canvas) &&
                              paint_reuse_matches(reuse, seed, desc);
    LiveSeedPlan copies{};
    if (seed)
    {
        copies = plan_live_seed(preserved, overwrite);
        if (reuse_target)
        {
            const LiveSeedPlan repair = plan_live_seed(reuse->difference, overwrite);
            // Keep the existing allocation and account for both copy size and count.
            // Either plan establishes all pixels the first operation preserves.
            if (repair.cost() <= copies.cost()) copies = repair;
        }
    }
    G2DSurface *target = reuse_target ? reuse->target : nullptr;
    G2DStatus status = G2D_OK;
    if (target) g2d_surface_retain(target);
    else status = g2d_surface_create_device_target(&desc, &target);
    if (status != G2D_OK) return status;

    G2DCommand commands[max_live_paint_ops + 8]{};
    G2DSurface *bitmaps[max_live_paint_ops]{};
    uint32_t used = 0;
    LivePaintCompletion observed{};
    observed.reused = reuse_target;
    observed.seed_pixels = copies.pixels;
    observed.seed_copies = copies.copies;
    for (const auto &region : copies.regions)
    {
        if (!region.width || !region.height) continue;
        const G2DRect from{seed_rect.x + (region.x - preserved.x), seed_rect.y + (region.y - preserved.y),
                           region.width, region.height};
        commands[used++] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, target, seed,
                            from, region.x, region.y, {}, 0};
    }
    for (uint32_t i = 0; i < 4; ++i)
    {
        const auto &strip = missing[i];
        if (!strip.width) continue;
        commands[used++] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, target, backing->strips[i],
                            {0, 0, strip.width, strip.height}, strip.x, strip.y, {}, 0};
        ++observed.seed_copies;
        observed.seed_pixels += g2d_damage_pixels(strip);
    }
    for (uint32_t i = 0; status == G2D_OK && i < count; ++i)
    {
        const auto &op = ops[i];
        const G2DRect damage = live_damage_in_canvas(canvas, op);
        if (!damage.width)
        {
            status = G2D_INVALID;
            break;
        }
        auto &command = commands[used++];
        command = {sizeof(G2DCommand), op.type, op.mode, target, nullptr, damage, 0, 0, op.color, op.alpha_threshold};
        if (op.type == G2D_OP_FILL) continue;
        if (!op.src || !g2d_damage_valid(op.rect, op.src->desc))
        {
            status = G2D_INVALID;
            break;
        }
        bitmaps[i] = paint_batch_snapshot_pixels(*op.src, op.rect);
        if (!bitmaps[i])
        {
            status = G2D_NO_MEMORY;
            break;
        }
        command.src = bitmaps[i];
        command.rect.x = command.rect.y = 0;
        command.dst_x  = damage.x;
        command.dst_y  = damage.y;
    }
    PaintSubmission completion{};
    if (status == G2D_OK) status = submit_resident_commands(commands, used, seed != nullptr, completion);
    for (auto *bitmap : bitmaps) g2d_surface_release(bitmap);
    if (status == G2D_OK && (!completion.observed || completion.device_commands != used || completion.cpu_commands))
        status = G2D_UNSUPPORTED;
    if (status == G2D_OK)
    {
        *surface = target;
        observed.commands = used;
        if (proof) *proof = observed;
    }
    else g2d_surface_release(target);
    return status;
}

static G2DStatus complete_device(PaintBatch *batch, const G2DSurfaceView &target, G2DSurface **surface,
                                 const G2DRect *publication, PaintBatchCompletion *proof,
                                 G2DRect *uploaded_patch, bool combine_uploads, bool skip_overwritten_init,
                                 const PaintSurfaceReuse *reuse, bool saving)
{
    if (proof) *proof = {};
    if (uploaded_patch) *uploaded_patch = {};
    if (!surface) return G2D_INVALID;
    *surface = nullptr;
    if (paint_batch_failed(batch)) return G2D_DEVICE_LOST;
    if (!batch || !g2d_driver_capabilities()) return G2D_UNSUPPORTED;
    if (!saving && !batch->count)
    {
        if (!batch->saved_prefix || !batch->seed || publication) return G2D_UNSUPPORTED;
        // The entire private image was completed by Save. With no later
        // draws it is already the image to publish.
        *surface = batch->seed;
        g2d_surface_retain(*surface);
        paint_batch_discard(batch);
        return G2D_OK;
    }
    const bool seeded = batch->seed != nullptr;
    const bool crop = !seeded && publication && uploaded_patch;
    // A small retained update must not download the old image merely to meet
    // the upload/checkpoint policy used for CPU-backed first frames.
    if (!seeded && ((publication && !crop) || (!saving && batch->pixels < minimum_device_pixels)))
        return G2D_UNSUPPORTED;
    if (publication && !g2d_damage_valid(*publication, target.desc)) return G2D_INVALID;
    if (batch->resized_seed && (!target.pixels || !g2d_damage_valid(batch->seed_destination, target.desc)))
        return G2D_INVALID;
    G2DSurfaceView backing = target;
    if (crop)
    {
        if (!(target.access & G2D_ACCESS_READ) ||
            g2d_surface_wrap(&backing, &target.desc, target.pixels, target.bytes, target.access) != G2D_OK)
            return G2D_INVALID;
        // Preserve private CPU writes inside the publication, including pixels
        // used by GPU blends. Nothing outside it belongs to this device image.
        const uint64_t offset = uint64_t(publication->y) * target.desc.stride_bytes + uint64_t(publication->x) * 4;
        backing.desc.width = publication->width;
        backing.desc.height = publication->height;
        backing.pixels = static_cast<uint8_t *>(target.pixels) + offset;
        backing.bytes -= offset;
    }
    const auto *recorded = batch->commands();
    const G2DRect full{0, 0, target.desc.width, target.desc.height};
    uint32_t count = 0;
    struct SeedStrips
    {
        G2DSurface *surfaces[4]{};
        void release()
        {
            for (auto &surface : surfaces)
            {
                g2d_surface_release(surface);
                surface = nullptr;
            }
        }
        ~SeedStrips() { release(); }
    } seed_strips;
    struct DeviceDestination
    {
        G2DSurface *surface{};
        ~DeviceDestination() { g2d_surface_release(surface); }
    } optimized;
    uint64_t initialized_pixels = 0, overwritten_pixels = 0, seed_pixels = 0;
    if (skip_overwritten_init && !publication && batch->count && g2d_surface_create_device_target &&
        paint_replaces_pixels(recorded[0].type, recorded[0].mode))
    {
        const auto &first = recorded[0];
        const G2DRect overwrite = first.type == G2D_OP_FILL ? first.rect :
                                  G2DRect{first.dst_x, first.dst_y, first.rect.width, first.rect.height};
        // Resizes may leave GPU-owned pixels unavailable on the CPU sheet.
        // CPU strips are valid only if the first draw replaces that entire overlap.
        const G2DRect overlap = gpu::intersect_rectangles(overwrite, batch->seed_destination);
        const bool have_backing = !batch->resized_seed ||
                                  g2d_damage_pixels(overlap) == g2d_damage_pixels(batch->seed_destination);
        const LiveSeedPlan init = plan_live_seed(full, overwrite);
        G2DSurfaceDesc desc = target.desc;
        desc.stride_bytes = uint64_t(desc.width) * 4;
        if (have_backing && init.pixels < g2d_damage_pixels(full) &&
            (!init.copies || (g2d_driver_capabilities() & G2D_CAP_BLIT)) &&
            desc.stride_bytes * desc.height <= maximum_surface_bytes &&
            g2d_surface_create_device_target(&desc, &optimized.surface) == G2D_OK)
        {
            const bool copy_seed = seeded && !batch->resized_seed;
            for (const auto &strip : init.regions)
            {
                if (!strip.width || !strip.height) continue;
                G2DSurface *source = copy_seed ? batch->seed : paint_batch_snapshot_pixels(target, strip);
                if (!source) break;
                if (!copy_seed) seed_strips.surfaces[count] = source;
                const auto from = copy_seed ? strip : G2DRect{0, 0, strip.width, strip.height};
                batch->resident_commands[count++] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA,
                                                     optimized.surface, source, from, strip.x, strip.y, {}, 0};
            }
            if (count == init.copies)
            {
                initialized_pixels = init.pixels;
                overwritten_pixels = g2d_damage_pixels(full) - init.pixels;
                if (copy_seed) seed_pixels = init.pixels;
            }
            else
            {
                seed_strips.release();
                g2d_surface_release(optimized.surface);
                optimized.surface = nullptr;
                count = 0;
            }
        }
    }
    G2DSurfaceDesc device_layout = target.desc;
    device_layout.stride_bytes = uint64_t(device_layout.width) * 4;
    const bool reused = publication && seeded && !batch->resized_seed &&
                        paint_reuse_matches(reuse, batch->seed, device_layout);
    if (reused)
    {
        // Keep the scratch destination separate from the CPU fallback surface.
        // A later batch may fail after this repair has already retired.
        g2d_surface_retain(reuse->target);
        optimized.surface = reuse->target;
        const auto *repairs = reuse->regions;
        bool use_regions = repairs && repairs->count && repairs->count <= G2DDamage::capacity;
        uint64_t repair_pixels = 0;
        for (uint32_t i = 0; use_regions && i < repairs->count; ++i)
        {
            use_regions = g2d_damage_valid(repairs->regions[i], device_layout);
            repair_pixels += g2d_damage_pixels(repairs->regions[i]);
        }
        // Overlapping writes can leave overlapping repair regions. Keep the
        // old one-copy plan if the smaller rectangles would copy more pixels.
        use_regions &= repair_pixels < g2d_damage_pixels(reuse->difference);
        const G2DRect *regions = use_regions ? repairs->regions : &reuse->difference;
        const uint32_t region_count = use_regions ? repairs->count : 1;
        for (uint32_t i = 0; i < region_count; ++i)
        {
            const auto &repair = regions[i];
            seed_pixels += g2d_damage_pixels(repair);
            batch->resident_commands[count++] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA,
                                                 optimized.surface, batch->seed, repair, repair.x, repair.y, {}, 0};
        }
    }
    if (saving && !seeded && !batch->count)
    {
        if (!g2d_surface_create_device_target) return G2D_UNSUPPORTED;
        auto status = g2d_surface_create_device_target(&device_layout, &optimized.surface);
        if (status != G2D_OK) return status;
        auto *snapshot = paint_batch_snapshot_pixels(target, full);
        if (!snapshot) return G2D_NO_MEMORY;
        seed_strips.surfaces[0] = snapshot;
        batch->resident_commands[count++] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA,
                                             optimized.surface, snapshot, full, 0, 0, {}, 0};
    }
    if (!optimized.surface && !(seeded ? ensure_surface(batch, target) : prepare_surface(batch, backing)))
        return G2D_NO_MEMORY;
    G2DSurface *destination_surface = optimized.surface ? optimized.surface : batch->surface;
    if (seeded && !optimized.surface)
    {
        const auto &destination = batch->seed_destination;
        if (batch->resized_seed)
        {
            G2DRect strips[4]{};
            gpu::rectangle_strips(full, destination, strips);
            for (const auto &strip : strips)
            {
                if (!strip.width || !strip.height) continue;
                G2DSurface *snapshot = paint_batch_snapshot_pixels(target, strip);
                if (!snapshot) return G2D_NO_MEMORY;
                seed_strips.surfaces[count] = snapshot;
                batch->resident_commands[count++] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA,
                                                     destination_surface, snapshot, {0, 0, strip.width, strip.height},
                                                     strip.x, strip.y, {}, 0};
            }
        }
        batch->resident_commands[count++] = {
            sizeof(G2DCommand),
            G2D_OP_BLIT,
            G2D_COPY_RGBA,
            destination_surface,
            batch->seed,
            batch->resized_seed ? batch->seed_source : full,
            batch->resized_seed ? destination.x : 0,
            batch->resized_seed ? destination.y : 0,
            {},
            0
        };
        seed_pixels = g2d_damage_pixels(batch->resized_seed ? batch->seed_source : full);
    }
    const uint32_t base_commands = count;
    PaintSubmission result{};
    uint32_t kinds = 0, counts[3]{}, checkpoint_blits = 0, wallpaper_blits = 0, opaque_wallpaper_blits = 0;
    G2DDamage writes{};
    const bool track_writes = proof && publication && seeded && !batch->resized_seed;
    const auto submit = [&] {
        BitmapUploads uploads;
        if (combine_uploads)
            merge_bitmap_uploads(batch->resident_commands, result.batches ? 0 : base_commands, count, uploads,
                                 *batch);
        const G2DStatus status = submit_resident_commands(batch->resident_commands, count, seeded, result);
        seed_strips.release();
        count = 0;
        return status;
    };
    for (uint32_t i = 0; i < batch->count; ++i)
    {
        auto &command = batch->resident_commands[count];
        command = recorded[i];
        if (publication && !clip_publication(&command, *publication)) continue;
        if (track_writes)
            writes.add(command.type == G2D_OP_FILL ? command.rect :
                           G2DRect{command.dst_x, command.dst_y, command.rect.width, command.rect.height});
        command.dst = destination_surface;
        if (crop)
        {
            if (command.type == G2D_OP_FILL)
            {
                command.rect.x -= publication->x;
                command.rect.y -= publication->y;
            }
            else
            {
                command.dst_x -= publication->x;
                command.dst_y -= publication->y;
            }
        }
        const uint32_t index = command.type - G2D_OP_FILL;
        ++counts[index];
        if (command.src)
        {
            checkpoint_blits += command.src == batch->checkpoint_sources[PAINT_CHECKPOINT_SCENE];
            if (command.src == batch->checkpoint_sources[PAINT_CHECKPOINT_WALLPAPER])
            {
                ++wallpaper_blits;
                opaque_wallpaper_blits += command.mode == G2D_COPY_RGB_OPAQUE;
            }
        }
        kinds |= 1U << index;
        if (++count == G2D_MAX_COMMANDS)
        {
            const auto status = submit();
            if (status != G2D_OK) return status;
        }
    }
    if (count)
    {
        const auto status = submit();
        if (status != G2D_OK) return status;
    }
    if (!result.batches) return G2D_UNSUPPORTED;
    const bool native = result.observed && result.device_commands == result.commands && !result.cpu_commands;
    if (saving && !native) return G2D_UNSUPPORTED;
    // Publish only after every group has completed. Until then the original
    // seed and command sources can still be used for CPU recovery.
    if (proof && native)
        *proof = {counts[0], counts[1], counts[2], result.device_commands, seed_pixels != 0, publication != nullptr,
                  result.batches, initialized_pixels, overwritten_pixels, seed_pixels, reused, checkpoint_blits,
                  wallpaper_blits, opaque_wallpaper_blits, writes};
    // Report each operation combination with and without a retained seed once.
    // The seed copy contributes to completion.command_count, not app blits.
    const uint32_t report = 1U << (kinds + (seeded ? 8U : 0U) + (publication ? 16U : 0U));
    auto &reported = result.batches > 1 ? reported_split_batches : reported_resident_batches;
    if (batch->resized_seed)
    {
        if (__atomic_fetch_add(&reported_resized_seed, 1U, __ATOMIC_RELAXED) < 8)
            write_serial_fmt("gpu paint: resident commands=%u seed=1 fills=%u blits=%u composites=%u "
                             "device_commands=%u cpu_commands=%u patch=%u seed_pixels=%llu reused=0 frame_copies=%u "
                             "batches=%u\n",
                             result.commands, counts[0], counts[1], counts[2], result.device_commands,
                             result.cpu_commands, uint32_t(publication != nullptr),
                             (unsigned long long)batch->seed_source.width * batch->seed_source.height,
                             base_commands - 1, result.batches);
    }
    else if (!(__atomic_fetch_or(&reported, report, __ATOMIC_RELAXED) & report))
        write_serial_fmt("gpu paint: resident commands=%u seed=%u fills=%u blits=%u composites=%u "
                         "device_commands=%u cpu_commands=%u patch=%u batches=%u\n",
                         result.commands, uint32_t(seeded), counts[0], counts[1], counts[2],
                         result.device_commands, result.cpu_commands, uint32_t(publication != nullptr), result.batches);
    // The destination leaves the private recorder permanently. A subsequent
    // frame cannot overwrite an image retained by scene capture or scanout.
    *surface = destination_surface;
    if (optimized.surface) optimized.surface = nullptr;
    else batch->surface = nullptr;
    if (crop) *uploaded_patch = {0, 0, publication->width, publication->height};
    paint_batch_discard(batch);
    return G2D_OK;
}

G2DStatus paint_batch_complete_device(PaintBatch *batch, const G2DSurfaceView &target, G2DSurface **surface,
                                      const G2DRect *publication, PaintBatchCompletion *proof,
                                      G2DRect *uploaded_patch, bool combine_uploads, bool skip_overwritten_init,
                                      const PaintSurfaceReuse *reuse)
{
    return complete_device(batch, target, surface, publication, proof, uploaded_patch, combine_uploads,
                           skip_overwritten_init, reuse, false);
}

G2DStatus paint_batch_save_checkpoint(PaintBatch **batch, const G2DSurfaceView &target, const G2DRect &client,
                                      G2DSurface **checkpoint, bool combine_uploads)
{
    *checkpoint = nullptr;
    if (!(g2d_driver_capabilities() & G2D_CAP_BLIT)) return G2D_UNSUPPORTED;
    if (!g2d_damage_valid(client, target.desc)) return G2D_INVALID;
    if (!prepare_batch(batch, target, 0, true)) return G2D_NO_MEMORY;
    G2DSurface *surface = nullptr;
    const auto error = complete_device(*batch, target, &surface, nullptr, nullptr, nullptr,
                                       combine_uploads, true, nullptr, true);
    if (error != G2D_OK) return error;
    if (!paint_batch_seed(batch, surface, client))
    {
        // Completion has consumed the prefix. It cannot be replayed from
        // the CPU backing if reseeding ever fails.
        (*batch)->failed = true;
        g2d_surface_release(surface);
        return G2D_DEVICE_LOST;
    }
    (*batch)->saved_prefix = true;
    *checkpoint = surface;
    return G2D_OK;
}

bool paint_batch_restore_checkpoint(PaintBatch **batch, const G2DSurfaceView &target, G2DSurface *checkpoint,
                                    const G2DRect &rect, PaintCheckpointLayer layer, G2DCopyMode mode)
{
    const uint64_t capabilities = g2d_driver_capabilities();
    G2DSurfaceDesc source{};
    if (layer >= PAINT_CHECKPOINT_COUNT || !(capabilities & G2D_CAP_BLIT) ||
        (mode != G2D_COPY_RGBA && !(mode == G2D_COPY_RGB_OPAQUE && (capabilities & G2D_CAP_PEEK_MASK))) ||
        g2d_surface_describe(checkpoint, &source) != G2D_OK ||
        !g2d_damage_valid(rect, source) || !g2d_damage_valid(rect, target.desc) ||
        !prepare_batch(batch, target, 1, true))
        return false;
    auto &paint = **batch;
    auto &source_slot = paint.checkpoint_sources[layer];
    if (source_slot && source_slot != checkpoint) return false;
    g2d_surface_retain(checkpoint);
    source_slot = checkpoint;
    paint.commands()[paint.count++] = {sizeof(G2DCommand), G2D_OP_BLIT, mode, nullptr, checkpoint,
                                      rect, rect.x, rect.y, {}, 0};
    record_damage(&paint, rect);
    return true;
}

bool paint_batch_fills(PaintBatch **batch, const G2DSurfaceView &target, const G2DRect *rects,
                       uint32_t count, G2DColor color, bool allow_multiple)
{
    if (!batch || !rects || !count || count >= G2D_MAX_COMMANDS || !(g2d_driver_capabilities() & G2D_CAP_FILL))
        return false;
    // The XAPI caller clips inclusive coordinates to the client first. Keep
    // the recorder strict and validate the whole primitive before queuing it.
    for (uint32_t i = 0; i < count; ++i)
    {
        const G2DRect &rect = rects[i];
        if (rect.x < 0 || rect.y < 0 || !rect.width || !rect.height ||
            uint64_t(rect.x) + rect.width > target.desc.width || uint64_t(rect.y) + rect.height > target.desc.height)
            return false;
    }
    if (!prepare_batch(batch, target, count, allow_multiple)) return false;
    auto *commands = (*batch)->commands();
    for (uint32_t i = 0; i < count; ++i)
    {
        G2DCommand &command = commands[(*batch)->count++];
        command             = {sizeof(G2DCommand), G2D_OP_FILL, 0, nullptr, nullptr, rects[i], 0, 0, color, 0};
        record_damage(*batch, rects[i]);
    }
    return true;
}

bool paint_batch_image(PaintBatch **batch, const G2DSurfaceView &target, int32_t x, int32_t y,
                       const G2DSurfaceView &source, const G2DRect &area, uint32_t type, uint32_t mode,
                       bool allow_multiple, bool retain_source)
{
    if (!batch) return false;
    G2DSurfaceView destination = target;
    G2DOperation   operation{type, mode, &destination, &source, area, x, y, {}, 0};
    const uint64_t capability = type == G2D_OP_BLIT ? G2D_CAP_BLIT : type == G2D_OP_COMPOSITE ? G2D_CAP_COMPOSITE : 0;
    if (!capability || !(g2d_driver_capabilities() & capability) || g2d_query_cpu(&operation) != G2D_OK)
    {
        paint_batch_flush(*batch, target);
        return false;
    }
    G2DRect rect = area;
    if (!clip_image(target, source, &rect, &x, &y)) return true;
    // An aliased CPU source must observe preceding deferred writes first.
    const uintptr_t from = reinterpret_cast<uintptr_t>(source.pixels);
    const uintptr_t to   = reinterpret_cast<uintptr_t>(target.pixels);
    if (from < to + target.bytes && to < from + source.bytes && !paint_batch_flush(*batch, target)) return false;
    if (!prepare_batch(batch, target, 1, allow_multiple)) return false;
    const uint64_t bytes = uint64_t(rect.width) * rect.height * 4;
    if (bytes > maximum_surface_bytes)
    {
        paint_batch_flush(*batch, target);
        return false;
    }
    if ((*batch)->source_bytes + bytes > maximum_surface_bytes && !paint_batch_flush(*batch, target)) return false;
    const bool cache = retain_source && bytes <= maximum_bitmap_bytes;
    G2DSurface *snapshot = cache ? find_bitmap(*batch, source, rect) : nullptr;
    if (!snapshot)
    {
        snapshot = paint_batch_snapshot_pixels(source, rect);
        if (!snapshot)
        {
            paint_batch_flush(*batch, target);
            return false;
        }
        if (cache) remember_bitmap(*batch, snapshot, bytes);
    }
    G2DCommand &command = (*batch)->commands()[(*batch)->count++];
    command             = {
        sizeof(G2DCommand), type, mode, nullptr, snapshot, {0, 0, rect.width, rect.height},
             x, y, {},
             0
    };
    (*batch)->source_bytes += bytes;
    record_damage(*batch, {x, y, rect.width, rect.height});
    return true;
}

bool paint_batch_composite_layers(PaintBatch **batch, const G2DSurfaceView &target, int32_t x, int32_t y,
                                  const G2DSurfaceView *layers, uint32_t count)
{
    if (!batch || !layers || !count || count > max_live_paint_ops || !(g2d_driver_capabilities() & G2D_CAP_COMPOSITE))
        return false;
    const G2DRect rect{0, 0, layers[0].desc.width, layers[0].desc.height};
    const G2DRect damage{x, y, rect.width, rect.height};
    if (!g2d_damage_valid(damage, target.desc)) return false;
    const uint64_t pixels = g2d_damage_pixels(rect);
    if (pixels > maximum_surface_bytes / (sizeof(uint32_t) * count)) return false;
    const uint64_t bytes = pixels * sizeof(uint32_t) * count;
    for (uint32_t i = 0; i < count; ++i)
    {
        auto output = target;
        const G2DOperation check{G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, &output, &layers[i], rect, x, y, {}, 0};
        if (layers[i].desc.width != rect.width || layers[i].desc.height != rect.height || g2d_query_cpu(&check) != G2D_OK)
            return false;
    }
    if (!prepare_batch(batch, target, count, true)) return false;
    auto &paint = **batch;
    if (paint.source_bytes + bytes > maximum_surface_bytes && !paint_batch_flush(&paint, target)) return false;

    G2DSurface *snapshots[max_live_paint_ops]{};
    for (uint32_t i = 0; i < count; ++i)
    {
        snapshots[i] = paint_batch_snapshot_pixels(layers[i], rect);
        if (!snapshots[i])
        {
            for (auto *snapshot : snapshots) g2d_surface_release(snapshot);
            return false;
        }
    }
    // The caller can draw the original text on CPU if any allocation failed.
    // Make all layers visible to the transaction only after every snapshot exists.
    for (uint32_t i = 0; i < count; ++i)
    {
        paint.commands()[paint.count++] = {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, nullptr,
                                          snapshots[i], rect, x, y, {}, 0};
        record_damage(&paint, damage);
    }
    paint.source_bytes += bytes;
    return true;
}

bool paint_batch_flush(PaintBatch *batch, const G2DSurfaceView &target)
{
    if (!batch) return true;
    if (!materialize_seed(batch, target)) return false;
    if (!batch->count) return !batch->failed;
    if (!execute_device_batch(batch, target))
    {
        G2DSurfaceView output = target;
        const auto *commands = batch->commands();
        for (uint32_t i = 0; i < batch->count; ++i)
        {
            const G2DCommand &command = commands[i];
            G2DSurfaceMap     source{};
            if (command.src)
            {
                auto mapped = g2d_cpu_begin(command.src, G2D_ACCESS_READ, &source);
                if (mapped != G2D_OK && batch->is_checkpoint_source(command.src) &&
                    g2d_readback_image(command.src) == G2D_OK)
                    mapped = g2d_cpu_wait_begin(command.src, G2D_ACCESS_READ, &source, G2D_DEVICE_TIMEOUT_NS);
                if (mapped != G2D_OK)
                {
                    batch->failed = true;
                    return false;
                }
            }
            G2DOperation operation{
                command.type,           command.mode,  &output,       command.src ? &source.view : nullptr,
                command.rect,           command.dst_x, command.dst_y, command.color,
                command.alpha_threshold};
            const G2DStatus status = g2d_execute(&operation);
            if (command.src) g2d_cpu_end(&source, nullptr);
            if (status != G2D_OK)
            {
                batch->failed = true;
                return false;
            }
        }
    }
    paint_batch_discard(batch);
    return true;
}

bool paint_batch_failed(const PaintBatch *batch)
{
    return batch && batch->failed;
}

void paint_batch_discard(PaintBatch *batch)
{
    if (!batch) return;
    const auto *commands = batch->commands();
    for (uint32_t i = 0; i < batch->count; ++i)
        g2d_surface_release(commands[i].src);
    free(batch->extra_commands);
    batch->extra_commands = nullptr;
    batch->command_capacity = 0;
    batch->count        = 0;
    batch->pixels       = 0;
    batch->source_bytes = 0;
    for (auto &source : batch->checkpoint_sources) source = nullptr;
    g2d_surface_release(batch->seed);
    batch->seed         = nullptr;
    batch->resized_seed = false;
    batch->saved_prefix = false;
    batch->failed      = false;
}

void paint_batch_destroy(PaintBatch *batch)
{
    if (!batch) return;
    paint_batch_discard(batch);
    for (const auto &bitmap : batch->bitmaps)
    {
        g2d_surface_release(bitmap.surface);
        if (bitmap.bytes) __atomic_fetch_sub(&bitmap_cache_bytes, bitmap.bytes, __ATOMIC_RELAXED);
    }
    g2d_surface_release(batch->surface);
    free(batch);
}
