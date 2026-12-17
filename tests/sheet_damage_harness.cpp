#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <vector>
#include <string>
#include <cstdarg>
#include <functional>
#include <algorithm>
#include <array>
#include <graphics/accel2d.h>
#include <graphics/accel2d_damage.h>
#include <graphics/accel2d_display.h>
#include <graphics/managed_compositor.h>
#include <graphics/occlusion.h>
#include <graphics/alpha_bounds.h>
#include <graphics/frame_timing.h>
#include <graphics/pixel_publish.h>
#include <graphics/rect_partition.h>
#include <graphics/accel2d_image.h>
#include <graphics/accel2d_device_frame.h>
#include <graphics/accel2d_external.h>
#include <graphics/window_gpu.h>
#include "graphics_delayed_device.h"

// Inspect each native batch before the next executor step retires it.
G2DStatus g2d_service_step(bool *made_progress);

struct SHEET_BUFFER { uint8_t r, g, b, a; };
struct SHEET
{
    SHEET *front;
    void *buffer;
    uint32_t width, height, type;
    int bx, by;
    SHEET *next;
    uint64_t buffer_generation;
};
struct SheetCursorSnapshot { int32_t x, y; uint32_t width, height; uint32_t rgba[64 * 64]; };
enum class PixelFormat { kRGBR, kBGRR };
struct FrameBufferConfig { void *frame_buffer; uint32_t pixels_per_scan_line; PixelFormat pixel_format; };
enum class GraphicsGpuComposedSceneState : uint8_t { Unavailable, Ready, Busy };
struct FoxLandPeek { SHEET_BUFFER *fl_peek_buffer; uint8_t *peek_sign; bool enabled; };
struct SHEET_INFO
{
    SHEET *start;
    void *temp_buffer;
    uint32_t scrx, scry;
    FoxLandPeek foxland;
    FrameBufferConfig *fbc;
    uint16_t sheet_num;
};
struct SheetDamageStats
{
    uint64_t queued_rects, merged_rects, flushed_rects, flushed_pixels, last_flush_ns, max_flush_ns;
    uint8_t max_queue_depth;
};
struct spin_t { bool held; };
#define SPIN_INIT {false}
static unsigned spin_depth, allocations, injected_mutations;
static bool fail_allocation, irq_enabled = true;
static bool graphics_worker, queue_worker = true, queue_locked;
static uint64_t queue_clock = 1;
static unsigned queue_sleeps;
static bool record_surface_descriptions;
static std::vector<G2DSurfaceDesc> surface_descriptions;
static bool fail_partial_source;
static unsigned partial_source_failures;
static bool inject_partial_source_failure();

extern "C" G2DStatus __real_g2d_surface_create(const G2DSurfaceDesc *, G2DSurface **);
extern "C" G2DStatus __wrap_g2d_surface_create(const G2DSurfaceDesc *desc, G2DSurface **surface)
{
    assert(!spin_depth);
    if (inject_partial_source_failure())
    {
        assert(surface);
        *surface = nullptr;
        return G2D_NO_MEMORY;
    }
    const auto status = __real_g2d_surface_create(desc, surface);
    if (status == G2D_OK && record_surface_descriptions) surface_descriptions.push_back(*desc);
    return status;
}

static bool graphics_gpu_is_worker() { return graphics_worker; }
static std::vector<gpu::FrameTime> measured_frames;
static void graphics_gpu_frame_started(uint64_t) { assert(!spin_depth); }
static void graphics_gpu_frame_ready(const gpu::FrameTime &frame)
{
    assert(!spin_depth && frame.request.requests && frame.ready_ns >= frame.started_ns);
    measured_frames.push_back(frame);
}
static bool small_compose_policy;
static bool native_copy_groups_policy;
static bool direct_gpu_policy;
static bool peek_mask_policy;
static bool direct_gpu_scene_busy;
static bool full_composition_policy, full_composition_active;
static uint32_t direct_gpu_format = G2D_RGBA8888;
static bool inspect_direct_frame, pump_on_sleep;
static G2DSurface *direct_gpu_scene;
static std::vector<uint8_t> inspected_gpu_frame;
static unsigned direct_gpu_present_calls;
static bool direct_gpu_group_reserved, hold_group_present;
static G2DStatus region_present_status = G2D_OK;
static std::vector<G2DRect> inspected_regions;
static std::vector<std::string> sheet_frame_diagnostics;
static std::vector<std::string> paint_output_diagnostics;
static bool sheet_frame_diagnostic_state_clear();

static uint64_t sheet_frame_diagnostic_value(const std::string &diagnostic, const char *field)
{
    const std::string key = std::string(field) + "=";
    const size_t position = diagnostic.find(key);
    assert(position != std::string::npos);
    const char *value = diagnostic.c_str() + position + key.size();
    char *end = nullptr;
    const uint64_t parsed = std::strtoull(value, &end, 10);
    assert(end != value);
    return parsed;
}

static G2DStatus inspect_device_present(void *, void *source, const G2DSurfaceDesc *desc)
{
    assert(!spin_depth && desc->format == G2D_RGBA8888);
    const auto &pixels = static_cast<GraphicsDelayedDevice::Surface *>(source)->pixels;
    inspected_gpu_frame = pixels; // Test-only observation of private device storage.
    return G2D_OK;
}
static G2DStatus inspect_device_present_regions(void *context, void *source, const G2DSurfaceDesc *desc,
                                               const G2DRect *regions, uint32_t count)
{
    if (region_present_status != G2D_OK) return region_present_status;
    inspected_regions.assign(regions, regions + count);
    return inspect_device_present(context, source, desc);
}
static bool graphics_gpu_prefer_copy_groups()
{
    return native_copy_groups_policy;
}
static bool graphics_gpu_peek_mask_enabled()
{
    return peek_mask_policy && (g2d_driver_capabilities() & G2D_CAP_PEEK_MASK);
}
bool graphics_gpu_can_present_composed()
{
    return direct_gpu_policy && !direct_gpu_scene_busy;
}
GraphicsGpuComposedSceneState graphics_gpu_composed_scene_state()
{
    if (!direct_gpu_policy || !direct_gpu_scene) return GraphicsGpuComposedSceneState::Unavailable;
    return direct_gpu_scene_busy ? GraphicsGpuComposedSceneState::Busy : GraphicsGpuComposedSceneState::Ready;
}
uint32_t graphics_gpu_composed_format()
{
    return direct_gpu_policy ? direct_gpu_format : 0;
}
[[maybe_unused]] bool graphics_gpu_begin_full_composition()
{
    assert(!spin_depth && !full_composition_active);
    full_composition_active = full_composition_policy && direct_gpu_policy;
    return full_composition_active;
}
[[maybe_unused]] void graphics_gpu_end_full_composition()
{
    assert(!spin_depth && full_composition_active);
    full_composition_active = false;
}
bool graphics_gpu_begin_composed_update()
{
    assert(!spin_depth && !direct_gpu_group_reserved);
    direct_gpu_group_reserved = (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS) != 0;
    return direct_gpu_group_reserved;
}
G2DStatus graphics_gpu_present_composed(G2DSurface *surface, const G2DRect *, uint32_t count = 1)
{
    assert(surface && !spin_depth);
    if (direct_gpu_scene_busy) return G2D_BUSY;
    if (direct_gpu_group_reserved)
    {
        assert(count >= 1 && count <= G2D_DISPLAY_MAX_REGIONS);
        if (hold_group_present) return G2D_BUSY;
    }
    G2DSurfaceDesc desc{};
    assert(g2d_surface_describe(surface, &desc) == G2D_OK && desc.format == direct_gpu_format);
    const G2DStatus status = inspect_direct_frame ? g2d_present_surface(surface) : G2D_OK;
    if (status != G2D_OK) return status;
    g2d_surface_retain(surface);
    g2d_surface_release(direct_gpu_scene);
    direct_gpu_scene = surface;
    direct_gpu_group_reserved = false;
    ++direct_gpu_present_calls;
    return G2D_OK;
}
G2DSurface *graphics_gpu_retain_composed_scene()
{
    if (!direct_gpu_policy || !direct_gpu_scene) return nullptr;
    g2d_surface_retain(direct_gpu_scene);
    return direct_gpu_scene;
}
void graphics_gpu_invalidate_composed_scene()
{
    direct_gpu_group_reserved = false;
    g2d_surface_release(direct_gpu_scene);
    direct_gpu_scene = nullptr;
}
static void graphics_diagnostics_printf(const char *format, ...)
{
    assert(!spin_depth);
    char text[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (std::strncmp(text, "sheet frame:", 12) == 0)
    {
        assert(sheet_frame_diagnostic_state_clear());
        sheet_frame_diagnostics.emplace_back(text);
    }
    if (std::strncmp(text, "GFXPERF PAINT_OUTPUT ", sizeof("GFXPERF PAINT_OUTPUT ") - 1) == 0)
    {
        assert(sheet_frame_diagnostic_state_clear());
        paint_output_diagnostics.emplace_back(text);
    }
}
static bool graphics_gpu_prefer_cpu_compose(uint64_t pixels)
{
    return small_compose_policy && pixels && pixels <= 16384;
}
bool g2d_platform_can_run() { return !spin_depth && !queue_locked; }
bool g2d_platform_is_worker() { return queue_worker; }
void g2d_state_lock() { assert(!queue_locked && !spin_depth); queue_locked = true; }
void g2d_state_unlock() { assert(queue_locked); queue_locked = false; }
uint64_t g2d_platform_now() { return queue_clock; }
void g2d_platform_sleep(uint64_t ns)
{
    ++queue_sleeps;
    queue_clock += ns;
    if (pump_on_sleep)
    {
        const bool previous = queue_worker;
        queue_worker = true;
        g2d_service();
        queue_worker = previous;
    }
}

bool g2d_platform_wait_completion(uint32_t *, uint32_t, uint64_t)
{
    return false;
}

void g2d_platform_notify_completion(uint32_t *event)
{
    __atomic_fetch_add(event, 1U, __ATOMIC_RELEASE);
}

void g2d_platform_notify_worker()
{
    assert(!spin_depth && !queue_locked);
}

G2DStatus g2d_platform_start_worker() { return G2D_OK; }
static size_t manager_copy_bytes, maximum_manager_copy_bytes, copied_total;
static unsigned copy_unlocks, free_calls;
static std::function<void()> after_copy_unlock, deferred_window_writer;
static unsigned lifetime_depth, lifetime_acquisitions;
static bool window_transaction_active()
{
    assert(spin_depth == 1 && !irq_enabled);
    return lifetime_depth != 0;
}
class WindowLifetimeGuard
{
public:
    WindowLifetimeGuard()
    {
        assert(!spin_depth && irq_enabled);
        ++lifetime_depth;
        ++lifetime_acquisitions;
    }
    ~WindowLifetimeGuard()
    {
        assert(!spin_depth && irq_enabled && lifetime_depth != 0);
        if (--lifetime_depth == 0 && deferred_window_writer)
        {
            auto action = deferred_window_writer;
            deferred_window_writer = {};
            action();
        }
    }
};
static spin_t *manager_lock;
static volatile uint64_t *generation;
static bool SheetIsRefreshing, SheetIsCreating, allow_to_flush = true;
static SHEET *ime_ct_sheet_img, *mouse_ct_sheet_img, *dock_ct_sheet, *permission_ct_sheet_img;
static constexpr int FixedSheetType = 0;
static std::vector<SHEET_BUFFER> framebuffer;
struct PresentedRect { int x1, y1, x2, y2; };
static std::vector<PresentedRect> presented;

static void spin_lock(spin_t *lock)
{
    assert(!lock->held && spin_depth == 0 && irq_enabled);
    irq_enabled = false;
    manager_copy_bytes = 0;
    lock->held = true;
    ++spin_depth;
}

static void spin_unlock(spin_t *lock)
{
    assert(lock->held && spin_depth == 1);
    lock->held = false;
    --spin_depth;
    irq_enabled = true;
    if (lock == manager_lock && manager_copy_bytes != 0)
    {
        ++copy_unlocks;
        if (after_copy_unlock)
        {
            auto action = after_copy_unlock;
            after_copy_unlock = {};
            action();
        }
    }
    // Deterministically simulate geometry changing between measurement and capture.
    if (lock == manager_lock && injected_mutations)
    {
        --injected_mutations;
        ++*generation;
    }
}

static void *test_malloc(size_t bytes)
{
    assert(spin_depth == 0);
    if (fail_allocation) return nullptr;
    ++allocations;
    return std::malloc(bytes);
}

static void test_free(void *buffer)
{
    assert(spin_depth == 0 && irq_enabled);
    ++free_calls;
    std::free(buffer);
}

static void *test_memcpy(void *destination, const void *source, size_t bytes)
{
    if (manager_lock && manager_lock->held)
    {
        assert(spin_depth == 1 && !irq_enabled);
        manager_copy_bytes += bytes;
        copied_total += bytes;
        maximum_manager_copy_bytes = std::max(maximum_manager_copy_bytes, manager_copy_bytes);
        assert(manager_copy_bytes <= 64 * 1024);
    }
    return std::memcpy(destination, source, bytes);
}

static uint64_t fixed_time_ns;

static uint64_t nanoTime()
{
    if (fixed_time_ns) return fixed_time_ns;
    static uint64_t now;
    return now += 20000000;
}

static bool fbdev_ready() { return true; }
static uint8_t *fbdev_kernel_framebuffer() { return reinterpret_cast<uint8_t *>(framebuffer.data()); }
static bool is_valid_sheet_buffer(void *buffer) { return buffer != nullptr; }
static void write_serial_string(const char *) { assert(spin_depth == 0); }
static bool try_write_serial_fmt(const char *, ...) { assert(spin_depth == 0); return true; }
static void graphics_animation_tick(uint64_t) { assert(spin_depth == 0); }
static void graphics_highlight_tick(uint64_t) { assert(spin_depth == 0); }
static void graphics_highlight_compose(SHEET_BUFFER *, int, int, int, int) { assert(spin_depth == 0 && lifetime_depth == 0); }
static void fbdev_present_kernel_region(uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2)
{
    assert(spin_depth == 0 && lifetime_depth == 0);
    presented.push_back({int(x1), int(y1), int(x2), int(y2)});
}
static void serial_redraw_screen_overlay_part(int, int, int, int) { assert(false); }
static void refresh_part_sheet(SHEET_INFO *, int, int, int, int);
void refresh_sheet_regions(SHEET_INFO *, const G2DRect *, uint32_t, int, int, uint64_t = 0, uint64_t = 0);
static SHEET_INFO *sht_img;
static unsigned rearmed_windows;
static void window_paint_rearm_live(const SHEET *sheet)
{
    assert(sheet && lifetime_depth && !spin_depth);
    ++rearmed_windows;
}

// The window registry is extracted from production. Captured-image ownership
// uses real managed surfaces; only the render-node FD provider is an adapter.
struct GfxRetainedImage { G2DSurface *surface; unsigned references; };
static unsigned live_capture_images;
static void gfx_retained_image_retain(GfxRetainedImage *image)
{
    if (image) ++image->references;
}
static void gfx_retained_image_release(GfxRetainedImage *image)
{
    assert(!spin_depth);
    if (image && !--image->references)
    {
        g2d_surface_release(image->surface);
        --live_capture_images;
        delete image;
    }
}
static G2DSurface *gfx_retained_image_surface(const GfxRetainedImage *image)
{
    return image->surface;
}
void lock_sheet_manager();
void unlock_sheet_manager();
void sheet_manager_note_mutation();
#include <window_gpu_registry.inc>
#define malloc test_malloc
#define free test_free
#define memcpy test_memcpy
#include <sheet_damage_production.inc>

static bool sheet_frame_diagnostic_state_clear()
{
    return !spin_depth && !lifetime_depth && irq_enabled && !SheetIsRefreshing &&
           !g_sheet_frame.active && !g_sheet_compose.active && g_sheet_flush_busy == 0;
}

static bool inject_partial_source_failure()
{
    if (!fail_partial_source || !g_sheet_compose.active || !g_sheet_compose.managed ||
        (!g_sheet_compose.layer_cursor.row && !g_sheet_compose.layer_cursor.column))
        return false;
    fail_partial_source = false;
    ++partial_source_failures;
    return true;
}
#undef malloc
#undef free
#undef memcpy

static SHEET *make_sheet(uint32_t width, uint32_t height, uint8_t value)
{
    auto *sheet = static_cast<SHEET *>(std::calloc(1, sizeof(SHEET)));
    sheet->width = width;
    sheet->height = height;
    sheet->buffer = std::malloc(size_t(width) * height * sizeof(SHEET_BUFFER));
    auto *buffer = static_cast<SHEET_BUFFER *>(sheet->buffer);
    for (size_t index = 0; index < size_t(width) * height; ++index) buffer[index] = {value, value, value, 255};
    return sheet;
}

static void test_independent_cursor_snapshot()
{
    SHEET *scene = make_sheet(64, 64, 18), *cursor = make_sheet(8, 8, 255);
    scene->next = cursor; cursor->front = scene; mouse_ct_sheet_img = cursor;
    SHEET_INFO manager = {scene, nullptr, 64, 64, {}, nullptr, 1};
    size_t count, bytes, captured; uint64_t gen;
    assert(sheet_set_cursor_separate(true));
    assert(calculate_sheet_snapshot_size(&manager, 0, 0, 64, 64, &count, &bytes, &gen));
    assert(count == 1 && bytes == 64 * 64 * sizeof(SHEET_BUFFER));
    sheet_move_cursor(cursor, 31, 27); // Never invalidate an unrelated multi-chunk scene capture.
    assert(g_sheet_generation == gen);
    std::vector<compose_entry> entries(count);
    std::vector<SHEET_BUFFER> pixels(bytes / sizeof(SHEET_BUFFER));
    assert(capture_sheet_snapshot(&manager, 0, 0, 64, 64, gen, entries.data(), count,
                                  pixels.data(), bytes, &captured));
    assert(captured == 1 && entries[0].buffer[0].r == 18);
    SheetCursorSnapshot snapshot{};
    assert(sheet_cursor_snapshot(&snapshot) && snapshot.x == 31 && snapshot.y == 27 && snapshot.width == 8);
    assert(snapshot.rgba[0] == 0xffffffffU);
    assert(sheet_flush_try_begin()); // Accepted scene ownership cannot be switched mid-frame.
    assert(!sheet_set_cursor_separate(false) && sheet_cursor_is_separate());
    sheet_flush_end();
    assert(sheet_set_cursor_separate(false));
    assert(calculate_sheet_snapshot_size(&manager, 0, 0, 64, 64, &count, &bytes, &gen) && count == 2);
    sheet_move_cursor(cursor, 32, 28);
    assert(g_sheet_generation != gen);
    mouse_ct_sheet_img = nullptr;
    std::free(cursor->buffer); std::free(cursor); std::free(scene->buffer); std::free(scene);
}

static void test_chunked_snapshot_and_reclamation()
{
    constexpr uint32_t width = 1280, height = 768;
    SHEET *first = make_sheet(width, height, 10);
    SHEET *second = make_sheet(width, height, 20);
    SHEET *third = make_sheet(width, height, 30);
    first->next = second;
    second->front = first;
    second->next = third;
    third->front = second;
    SHEET_INFO manager = {first, nullptr, width, height, {}, nullptr, 2};
    size_t count, bytes, captured;
    uint64_t planned_generation;
    assert(calculate_sheet_snapshot_size(&manager, 0, 0, width, height, &count, &bytes, &planned_generation));
    assert(count == 3 && bytes > 10 * 1024 * 1024);
    std::vector<compose_entry> entries(count);
    std::vector<SHEET_BUFFER> pixels(bytes / sizeof(SHEET_BUFFER));
    size_t copy_before = copied_total;
    unsigned unlocks_before = copy_unlocks;
    assert(capture_sheet_snapshot(&manager, 0, 0, width, height, planned_generation,
                                  entries.data(), count, pixels.data(), bytes, &captured));
    assert(captured == count && copied_total - copy_before == bytes);
    assert(copy_unlocks - unlocks_before >= (bytes + 65535) / 65536);
    assert(maximum_manager_copy_bytes == 65536);
    for (size_t index = 0; index < count; ++index)
    {
        assert(entries[index].buffer == pixels.data() + index * size_t(width) * height);
        assert(entries[index].buffer[0].r == (index + 1) * 10);
        assert(entries[index].buffer[size_t(width) * height - 1].r == (index + 1) * 10);
    }

    // A real delete frees the current source immediately between two chunks.
    // The next chunk must reject the generation before traversing freed memory.
    unsigned frees_before = free_calls;
    after_copy_unlock = [&] { delete_sheet(&manager, first); };
    assert(!capture_sheet_snapshot(&manager, 0, 0, width, height, planned_generation,
                                   entries.data(), count, pixels.data(), bytes, &captured));
    assert(captured == 0 && manager.start == second && second->front == nullptr);
    assert(free_calls == frees_before + 2 && manager.sheet_num == 1);
    // Passing the detached identity again never dereferences or frees it.
    delete_sheet(&manager, first);
    assert(free_calls == frees_before + 2);

    assert(calculate_sheet_snapshot_size(&manager, 0, 0, width, height, &count, &bytes, &planned_generation));
    assert(capture_sheet_snapshot(&manager, 0, 0, width, height, planned_generation,
                                  entries.data(), count, pixels.data(), bytes, &captured));
    assert(captured == 2 && entries[0].buffer[0].r == 20 && entries[1].buffer[0].r == 30);

    // A complete pixel commit without a geometry change also invalidates an
    // in-progress capture. A successful retry contains only the new pixels.
    after_copy_unlock = [&] {
        lock_sheet_manager();
        auto *buffer = static_cast<SHEET_BUFFER *>(second->buffer);
        for (size_t index = 0; index < size_t(width) * height; ++index) buffer[index] = {44, 44, 44, 255};
        sheet_manager_note_mutation();
        unlock_sheet_manager();
    };
    assert(!capture_sheet_snapshot(&manager, 0, 0, width, height, planned_generation,
                                   entries.data(), count, pixels.data(), bytes, &captured));
    assert(captured == 0);
    assert(calculate_sheet_snapshot_size(&manager, 0, 0, width, height, &count, &bytes, &planned_generation));
    assert(capture_sheet_snapshot(&manager, 0, 0, width, height, planned_generation,
                                  entries.data(), count, pixels.data(), bytes, &captured));
    assert(entries[0].buffer[0].r == 44 && entries[0].buffer[size_t(width) * height - 1].r == 44);

    // Replacing the source buffer and freeing it is safe for the same reason.
    after_copy_unlock = [&] {
        void *replacement = std::calloc(size_t(width) * height, sizeof(SHEET_BUFFER));
        lock_sheet_manager();
        void *retired = second->buffer;
        second->buffer = replacement;
        second->width = width / 2;
        sheet_manager_note_mutation();
        unlock_sheet_manager();
        test_free(retired);
    };
    assert(!capture_sheet_snapshot(&manager, 0, 0, width, height, planned_generation,
                                   entries.data(), count, pixels.data(), bytes, &captured));
    assert(captured == 0);
    assert(calculate_sheet_snapshot_size(&manager, 0, 0, width, height, &count, &bytes, &planned_generation));
    assert(capture_sheet_snapshot(&manager, 0, 0, width, height, planned_generation,
                                  entries.data(), count, pixels.data(), bytes, &captured));
    assert(entries[0].width == width / 2 && entries[0].buffer[0].r == 0);

    // List order changes cannot silently apply an old ordinal to another sheet.
    after_copy_unlock = [&] {
        lock_sheet_manager();
        manager.start = third;
        third->front = nullptr;
        third->next = second;
        second->front = third;
        second->next = nullptr;
        sheet_manager_note_mutation();
        unlock_sheet_manager();
    };
    assert(!capture_sheet_snapshot(&manager, 0, 0, width, height, planned_generation,
                                   entries.data(), count, pixels.data(), bytes, &captured));
    assert(captured == 0);
    assert(calculate_sheet_snapshot_size(&manager, 0, 0, width, height, &count, &bytes, &planned_generation));
    assert(capture_sheet_snapshot(&manager, 0, 0, width, height, planned_generation,
                                  entries.data(), count, pixels.data(), bytes, &captured));
    assert(entries[0].buffer[0].r == 30 && entries[1].buffer[0].r == 0);
    delete_sheet(&manager, second); // tail
    delete_sheet(&manager, third);  // only remaining node
    assert(manager.start == nullptr && manager.sheet_num == uint16_t(-1));

    // One row can exceed the byte budget; it must be split horizontally too.
    SHEET *wide = make_sheet(20000, 3, 77);
    auto *wide_source = static_cast<SHEET_BUFFER *>(wide->buffer);
    for (size_t index = 0; index < 60000; ++index)
        wide_source[index] = {uint8_t(index % 251), uint8_t(index / 251), 55, 255};
    manager = {wide, nullptr, 20000, 3, {}, nullptr, 0};
    assert(calculate_sheet_snapshot_size(&manager, 5, 1, 19998, 3, &count, &bytes, &planned_generation));
    entries.resize(count);
    pixels.resize(bytes / sizeof(SHEET_BUFFER));
    assert(capture_sheet_snapshot(&manager, 5, 1, 19998, 3, planned_generation,
                                  entries.data(), count, pixels.data(), bytes, &captured));
    for (size_t row = 0; row < 2; ++row)
        for (size_t column = 0; column < 19993; ++column)
        {
            const auto &pixel = pixels[row * 19993 + column];
            size_t source_index = (row + 1) * 20000 + column + 5;
            assert(pixel.r == source_index % 251 && pixel.g == uint8_t(source_index / 251));
        }

    // A publication after the only/last chunk is caught by the final whole
    // snapshot validation, even though no next chunk will acquire the lock.
    assert(calculate_sheet_snapshot_size(&manager, 0, 0, 1, 1, &count, &bytes, &planned_generation));
    after_copy_unlock = [] {
        lock_sheet_manager();
        sheet_manager_note_mutation();
        unlock_sheet_manager();
    };
    assert(!capture_sheet_snapshot(&manager, 0, 0, 1, 1, planned_generation,
                                   entries.data(), count, pixels.data(), bytes, &captured));
    assert(captured == 0);
    delete_sheet(&manager, wide);
    assert(calculate_sheet_snapshot_size(&manager, 0, 0, 20000, 3, &count, &bytes, &planned_generation));
    assert(count == 0 && bytes == 0);
    assert(capture_sheet_snapshot(&manager, 0, 0, 20000, 3, planned_generation,
                                  nullptr, 0, nullptr, 0, &captured) && captured == 0);

    SHEET *small = make_sheet(4, 1, 9);
    manager = {small, nullptr, 4, 1, {}, nullptr, 0};
    assert(calculate_sheet_snapshot_size(&manager, 0, 0, 4, 1, &count, &bytes, &planned_generation));
    size_t copied_before_capacity_failure = copied_total;
    assert(!capture_sheet_snapshot(&manager, 0, 0, 4, 1, planned_generation,
                                   entries.data(), count, pixels.data(), bytes - sizeof(SHEET_BUFFER), &captured));
    assert(!captured && copied_total == copied_before_capacity_failure);
    delete_sheet(&manager, small);

    SHEET *left = make_sheet(1, 1, 1), *middle = make_sheet(1, 1, 2), *right = make_sheet(1, 1, 3);
    left->next = middle;
    middle->front = left;
    middle->next = right;
    right->front = middle;
    manager = {left, nullptr, 1, 1, {}, nullptr, 2};
    delete_sheet(&manager, middle);
    assert(left->next == right && right->front == left && manager.sheet_num == 1);
    delete_sheet(&manager, left);
    delete_sheet(&manager, right);
    assert(!manager.start && !spin_depth && irq_enabled && !SheetIsCreating);
}

static void test_legacy_composition_pixels()
{
    constexpr uint32_t width = 7, height = 5, stride = 10;
    for (bool peek_enabled : {false, true})
        for (auto format : {PixelFormat::kRGBR, PixelFormat::kBGRR})
        {
            SHEET *bottom = make_sheet(7, 5, 0), *middle = make_sheet(4, 4, 0), *top = make_sheet(5, 4, 0);
            bottom->bx = bottom->by = -1;
            middle->bx              = 2;
            middle->type            = 1;
            top->bx                 = 1;
            top->by                 = 2;
            bottom->next            = middle;
            middle->front           = bottom;
            middle->next            = top;
            top->front              = middle;
            dock_ct_sheet           = middle;
            for (auto *sheet : {bottom, middle, top})
                for (unsigned index = 0; index < sheet->width * sheet->height; ++index)
                    static_cast<SHEET_BUFFER *>(sheet->buffer)[index] = {
                        uint8_t(index * 13 + sheet->width), uint8_t(index * 7), uint8_t(220 - index),
                        std::array<uint8_t, 5>{0, 1, 127, 254, 255}
                         [index % 5]
                    };
            std::vector<SHEET_BUFFER> composition(width * height, {9, 8, 7, 6});
            auto                      expected = composition;
            std::vector<SHEET_BUFFER> peek(width * height);
            std::vector<uint8_t>      signs(width * height, 17), expected_signs = signs;
            for (unsigned index = 0; index < peek.size(); ++index)
                peek[index] = {
                    uint8_t(90 + index), 35, 170, std::array<uint8_t, 3>{0, 128, 255}
                          [index % 3]
                };
            framebuffer.assign(stride * height, {0xdd, 0xdd, 0xdd, 0xdd});
            auto              expected_framebuffer = framebuffer;
            FrameBufferConfig config{framebuffer.data(), stride, format};
            SHEET_INFO        manager{
                bottom, composition.data(), width, height, {peek.data(), signs.data(), peek_enabled},
                    &config, 2
            };
            for (int y = 1; y < 4; ++y)
                for (int x = 1; x < 6; ++x)
                {
                    SHEET_BUFFER result{};
                    uint8_t      sign = 0;
                    for (auto *sheet : {bottom, middle, top})
                    {
                        int sx = x - sheet->bx, sy = y - sheet->by;
                        if (sx < 0 || sy < 0 || sx >= int(sheet->width) || sy >= int(sheet->height)) continue;
                        auto source = static_cast<SHEET_BUFFER *>(sheet->buffer)[sy * sheet->width + sx];
                        if (!source.a) continue;
                        if (source.a == 255)
                        {
                            result = source;
                            sign   = 0;
                            continue;
                        }
                        result.r = (source.r * source.a + result.r * (255 - source.a)) >> 8;
                        result.g = (source.g * source.a + result.g * (255 - source.a)) >> 8;
                        result.b = (source.b * source.a + result.b * (255 - source.a)) >> 8;
                        if (sheet->type != FixedSheetType) sign = 1;
                    }
                    if (peek_enabled && sign)
                    {
                        auto source = peek[y * width + x];
                        result.r    = (source.r * source.a + result.r * (255 - source.a)) >> 8;
                        result.g    = (source.g * source.a + result.g * (255 - source.a)) >> 8;
                        result.b    = (source.b * source.a + result.b * (255 - source.a)) >> 8;
                    }
                    expected[y * width + x] = result;
                    if (peek_enabled) expected_signs[y * width + x] = 0;
                    if (format == PixelFormat::kBGRR) result = {result.b, result.g, result.r, 0};
                    expected_framebuffer[y * stride + x] = result;
                }
            assert(sheet_flush_try_begin());
            assert(refresh_part_sheet_compose(&manager, 1, 1, 6, 4));
            sheet_flush_end();
            assert(!std::memcmp(composition.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)));
            assert(signs == expected_signs);
            assert(!std::memcmp(framebuffer.data(), expected_framebuffer.data(),
                                framebuffer.size() * sizeof(SHEET_BUFFER)));
            std::vector<SHEET_BUFFER> captured(width * height);
            assert(copy_screen_snapshot(&manager, captured.data(), captured.size()));
            assert(!std::memcmp(captured.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)));
            dock_ct_sheet = nullptr;
            delete_sheet(&manager, top);
            delete_sheet(&manager, middle);
            delete_sheet(&manager, bottom);
        }
}

static void test_peek_rectangles_and_pending_batches()
{
    constexpr uint32_t width = 64, height = 160;
    // Stay below the queue's intentional full-screen promotion threshold.
    constexpr uint32_t right = width - 19, bottom_edge = height - 2;
    for (bool fragmented : {false, true})
    {
        std::vector<SHEET_BUFFER> background(width * height, {30, 60, 90, 255});
        std::vector<SHEET_BUFFER> glass(width * height), foreground(width * height), peek(width * height);
        std::vector<SHEET_BUFFER> composition(width * height, {9, 8, 7, 6}), expected = composition;
        std::vector<uint8_t> signs(width * height, 17), expected_signs = signs;
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                const size_t i = size_t(y) * width + x;
                // The rectangular case has long repeated runs, split by an
                // opaque occluder. The checkerboard forces multiple batches.
                const bool marked = fragmented ? (x + y) % 2 == 0 : x >= 8 && x < 56;
                glass[i] = {uint8_t(80 + x), uint8_t(y), 180, uint8_t(marked ? 127 : 0)};
                foreground[i] = {17, 25, 33, uint8_t(x >= 24 && x < 40 && y >= 40 && y < 110 ? 255 : 0)};
                peek[i] = {uint8_t(x), uint8_t(200 - y), 170,
                            std::array<uint8_t, 3>{0, 128, 255}[(x + y) % 3]};
            }
        framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
        auto expected_framebuffer = framebuffer;
        for (uint32_t y = 2; y < bottom_edge; ++y)
            for (uint32_t x = 3; x < right; ++x)
            {
                const size_t i = size_t(y) * width + x;
                auto pixel = background[i];
                auto blend = [&](const SHEET_BUFFER &source) {
                    pixel.r = (source.r * source.a + pixel.r * (255 - source.a)) >> 8;
                    pixel.g = (source.g * source.a + pixel.g * (255 - source.a)) >> 8;
                    pixel.b = (source.b * source.a + pixel.b * (255 - source.a)) >> 8;
                };
                if (glass[i].a) blend(glass[i]);
                if (foreground[i].a)
                    pixel = foreground[i];
                else if (glass[i].a)
                    blend(peek[i]);
                expected[i] = expected_framebuffer[i] = pixel;
                expected_signs[i] = 0;
            }
        SHEET bottom = {nullptr, background.data(), width, height, FixedSheetType, 0, 0, nullptr, 0};
        SHEET middle = {&bottom, glass.data(), width, height, 1, 0, 0, nullptr, 0};
        SHEET top = {&middle, foreground.data(), width, height, 1, 0, 0, nullptr, 0};
        bottom.next = &middle;
        middle.next = &top;
        FrameBufferConfig config{framebuffer.data(), width, PixelFormat::kRGBR};
        SHEET_INFO manager{&bottom, composition.data(), width, height,
                            {peek.data(), signs.data(), true}, &config, 2};
        GraphicsDelayedDevice device;
        device.install();
        graphics_worker = true;
        queue_worker = false;
        presented.clear();
        const auto sleeps_before = queue_sleeps;
        refresh_part_sheet(&manager, 3, 2, right, bottom_edge);
        unsigned peek_yields = 0;
        auto advance = [&]() {
            const bool peek_phase = g_sheet_compose.active && g_sheet_compose.phase == SheetComposePhase::Peek;
            const auto before = std::count(signs.begin(), signs.end(), uint8_t(1));
            flush_sheet_damage_queue_now(&manager);
            if (fragmented && peek_phase)
            {
                const auto after = std::count(signs.begin(), signs.end(), uint8_t(1));
                // The deterministic clock expires the CPU budget after each
                // accepted one-pixel run. Old code consumed a whole batch.
                assert(before - after <= 1);
                if (sheet_cpu_work_pending()) ++peek_yields;
            }
        };
        advance();
        // An accepted but unfinished batch retains its private frame. Repeated
        // continuation attempts must not publish or blend any pixel twice.
        for (unsigned i = 0; i < 10000 && !device.active; ++i)
        {
            queue_worker = true;
            g2d_service();
            queue_worker = false;
            advance();
        }
        assert(device.active && presented.empty() && g_sheet_frame.active);
        assert(framebuffer[width + 3].r == 0xdd && queue_sleeps == sleeps_before);
        device.complete = true;
        for (unsigned i = 0; g_sheet_frame.active && i < 10000; ++i)
        {
            queue_worker = true;
            g2d_service();
            queue_worker = false;
            advance();
        }
        assert(!g_sheet_frame.active && !g_sheet_damage_queue.pending && presented.size() == 1);
        for (size_t i = 0; i < expected.size(); ++i)
            if (std::memcmp(&composition[i], &expected[i], sizeof(SHEET_BUFFER)))
            {
                const auto a = composition[i], b = expected[i];
                std::fprintf(stderr, "Peek fragmented=%u pixel=(%zu,%zu) actual=%u,%u,%u,%u expected=%u,%u,%u,%u\n",
                             fragmented, i % width, i / width, a.r, a.g, a.b, a.a, b.r, b.g, b.b, b.a);
                assert(false);
            }
        assert(!std::memcmp(framebuffer.data(), expected_framebuffer.data(),
                            framebuffer.size() * sizeof(SHEET_BUFFER)));
        assert(signs == expected_signs && queue_sleeps == sleeps_before);
        if (fragmented)
            assert(device.batches > 1 && device.executed > G2D_MAX_COMMANDS && peek_yields > G2D_MAX_COMMANDS);
        else
            assert(device.batches == 1 && device.executed < 16);
        std::printf("Peek %s: %u commands, %u batches, exact clipped pixels and pending continuation PASS\n",
                    fragmented ? "fragmented" : "rectangular", device.executed, device.batches);
        queue_worker = true;
        graphics_worker = false;
        assert(g_managed_compositor.close() == G2D_OK);
        device.remove();
    }
}

static void test_small_peek_view_on_full_hd_screen()
{
    constexpr uint32_t width = 1920, height = 1080;
    std::vector<SHEET_BUFFER> background(width * height, {31, 71, 113, 255});
    std::vector<SHEET_BUFFER> glass(width * height, {47, 89, 173, 127});
    std::vector<SHEET_BUFFER> peek(width * height), composition(width * height, {9, 8, 7, 6});
    auto expected = composition;
    std::vector<uint8_t> signs(width * height);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
            peek[y * width + x] = {uint8_t(x), uint8_t(y), uint8_t(x + y),
                                   std::array<uint8_t, 3>{0, 128, 255}[(x + y) % 3]};
    framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
    SHEET lower{nullptr, background.data(), width, height, FixedSheetType, 0, 0, nullptr, 0};
    SHEET upper{&lower, glass.data(), width, height, 1, 0, 0, nullptr, 0};
    lower.next = &upper;
    FrameBufferConfig config{framebuffer.data(), width, PixelFormat::kRGBR};
    SHEET_INFO manager{&lower, composition.data(), width, height, {peek.data(), signs.data(), true}, &config, 2};
    GraphicsDelayedDevice device;
    device.install();
    device.complete = true;
    graphics_worker = true;
    queue_worker = false;
    surface_descriptions.clear();
    record_surface_descriptions = true;
    for (unsigned frame = 0; frame < 3; ++frame)
    {
        const int left = frame == 1 ? 10 : 1700, top = frame == 1 ? 60 : 900;
        for (int y = top; y < top + 24; ++y)
            for (int x = left; x < left + 32; ++x)
            {
                const size_t i = size_t(y) * width + x;
                auto p = background[i];
                const auto blend = [&](const SHEET_BUFFER &s) {
                    p.r = (s.r * s.a + p.r * (255 - s.a)) >> 8;
                    p.g = (s.g * s.a + p.g * (255 - s.a)) >> 8;
                    p.b = (s.b * s.a + p.b * (255 - s.a)) >> 8;
                };
                blend(glass[i]);
                blend(peek[i]); // PEEK applies the shift even at alpha 0/255.
                expected[i] = p;
            }
        refresh_part_sheet(&manager, left, top, left + 32, top + 24);
        flush_sheet_damage_queue_now(&manager);
        for (unsigned step = 0; g_sheet_frame.active && step < 10000; ++step)
        {
            queue_worker = true;
            g2d_service();
            queue_worker = false;
            flush_sheet_damage_queue_now(&manager);
        }
        assert(!g_sheet_frame.active && !g_sheet_damage_queue.pending);
        assert(!std::memcmp(composition.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)));
    }
    record_surface_descriptions = false;
    unsigned full_sized = 0;
    uint64_t source_bytes = 0;
    for (const auto &desc : surface_descriptions)
        if (desc.width >= width && desc.height >= height)
            ++full_sized;
        else
            source_bytes += desc.stride_bytes * desc.height;
    assert(full_sized == 1); // Only the persistent destination; never a full-screen Peek source.
    assert(source_bytes <= 3ULL * 64 * 64 * 4);
    std::printf("Full HD Peek: 32x24 damage uses %llu source bytes, exact offset/stride/endpoint pixels PASS\n",
                static_cast<unsigned long long>(source_bytes));
    queue_worker = true;
    graphics_worker = false;
    assert(g_managed_compositor.close() == G2D_OK);
    device.remove();
}

static void test_opaque_cover_and_pending_spans()
{
    constexpr uint32_t width = 320, height = 240;
    for (unsigned variant = 0; variant < 4; ++variant)
    {
        const bool border = variant != 0, use_peek = variant >= 2, fail_source = variant == 3;
        std::vector<SHEET_BUFFER> background(width * height, {31, 53, 79, 255});
        std::vector<SHEET_BUFFER> middle(width * height, {101, 37, 193, 127});
        std::vector<SHEET_BUFFER> top(width * height, {73, 151, 29, 255});
        std::vector<SHEET_BUFFER> composition(width * height, {9, 8, 7, 6}), expected = composition;
        std::vector<SHEET_BUFFER> peek(width * height, {101, 77, 13, 129});
        std::vector<uint8_t> signs(width * height);
        for (size_t i = 0; i < peek.size(); ++i) peek[i].a = std::array<uint8_t, 3>{0, 128, 255}[i % 3];
        if (border)
            for (uint32_t y = 0; y < height; ++y)
                for (uint32_t x = 0; x < width; ++x)
                    if (x < 32 || y < 32 || x >= width - 32 || y >= height - 32 || (x == 96 && y == 96))
                        top[y * width + x].a = (x + y) % 3 ? 127 : 0;
        for (size_t i = 0; i < expected.size(); ++i)
        {
            auto p = background[i];
            for (auto source : {middle[i], top[i]})
            {
                if (source.a == 255) p = source;
                else if (source.a)
                {
                    p.r = (source.r * source.a + p.r * (255 - source.a)) >> 8;
                    p.g = (source.g * source.a + p.g * (255 - source.a)) >> 8;
                    p.b = (source.b * source.a + p.b * (255 - source.a)) >> 8;
                }
            }
            if (use_peek && top[i].a != 255)
            {
                const auto source = peek[i];
                p.r = (source.r * source.a + p.r * (255 - source.a)) >> 8;
                p.g = (source.g * source.a + p.g * (255 - source.a)) >> 8;
                p.b = (source.b * source.a + p.b * (255 - source.a)) >> 8;
            }
            expected[i] = p;
        }
        framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
        SHEET first{nullptr, background.data(), width, height, FixedSheetType, 0, 0, nullptr, 0};
        SHEET second{&first, middle.data(), width, height, 1, 0, 0, nullptr, 0};
        SHEET third{&second, top.data(), width, height, 1, 0, 0, nullptr, 0};
        first.next = &second;
        second.next = &third;
        FrameBufferConfig config{framebuffer.data(), width, PixelFormat::kRGBR};
        SHEET_INFO manager{&first, composition.data(), width, height,
                            {peek.data(), signs.data(), use_peek}, &config, 3};
        GraphicsDelayedDevice device;
        device.install();
        graphics_worker = true;
        queue_worker = false;
        presented.clear();
        uint32_t recorded_batches = 0;
        uint64_t drawn_pixels = 0;
        const auto sleeps_before = queue_sleeps;
        auto advance = [&] {
            queue_worker = true;
            bool progress{};
            g2d_service_step(&progress);
            if (device.batches != recorded_batches)
            {
                assert(device.batches == recorded_batches + 1);
                recorded_batches = device.batches;
                for (uint32_t i = 0; i < device.count; ++i)
                    if (device.commands[i].type != G2D_OP_FILL &&
                        !(device.commands[i].type == G2D_OP_COMPOSITE &&
                          device.commands[i].mode == G2D_BLEND_LEGACY_PEEK))
                        drawn_pixels += uint64_t(device.commands[i].rect.width) * device.commands[i].rect.height;
            }
            queue_worker = false;
            flush_sheet_damage_queue_now(&manager);
        };
        fail_partial_source = fail_source;
        partial_source_failures = 0;
        measured_frames.clear();
        refresh_part_sheet(&manager, 0, 0, width, height);
        flush_sheet_damage_queue_now(&manager);
        if (fail_source)
        {
            for (unsigned i = 0; sheet_cpu_work_pending() && i < 1000; ++i)
                flush_sheet_damage_queue_now(&manager);
            assert(partial_source_failures == 1 && !device.batches && !g_sheet_frame.active);
        }
        else
        {
            for (unsigned i = 0; i < 20; ++i) advance();
            assert(device.active && presented.empty() && g_sheet_frame.active);
            assert(measured_frames.empty()); // An unfinished composition cannot be timed as a displayed frame.
            assert(queue_sleeps == sleeps_before);
            device.complete = true;
            for (unsigned i = 0; g_sheet_frame.active && i < 10000; ++i) advance();
        }
        assert(!g_sheet_frame.active && !g_sheet_damage_queue.pending && presented.size() == 1);
        assert(measured_frames.size() == 1 && measured_frames[0].full && !measured_frames[0].failed);
        assert(measured_frames[0].request.full_requests == 1 && measured_frames[0].width == width &&
               measured_frames[0].height == height);
        assert(!std::memcmp(composition.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)));
        assert(drawn_pixels < 3ULL * width * height * 3 / 4);
        if (!border) assert(drawn_pixels == uint64_t(width) * height && device.executed == 2);
        std::printf("Desktop opaque cover: border=%u peek=%u source_failure=%u native layer pixels=%llu instead of %u, "
                    "pending exact pixels PASS\n",
                    border, use_peek, fail_source, static_cast<unsigned long long>(drawn_pixels), 3 * width * height);
        queue_worker = true;
        graphics_worker = false;
        assert(g_managed_compositor.close() == G2D_OK);
        device.remove();
    }
}

static void test_cpu_and_gpu_composition_transitions()
{
    constexpr uint32_t width = 160, height = 160;
    std::vector<SHEET_BUFFER> background(width * height, {30, 60, 90, 255});
    std::vector<SHEET_BUFFER> composition(width * height, {9, 8, 7, 6});
    framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
    SHEET bottom = {nullptr, background.data(), width, height, FixedSheetType, 0, 0, nullptr, 0};
    FrameBufferConfig config{framebuffer.data(), width, PixelFormat::kRGBR};
    SHEET_INFO manager{&bottom, composition.data(), width, height, {}, &config, 0};
    GraphicsDelayedDevice device;
    device.install();
    graphics_worker = true;
    queue_worker = false;
    small_compose_policy = true;
    for (bool small : {false, true, false, true})
    {
        const auto batches_before = device.batches;
        const int right = small ? 90 : int(width), lower = small ? 90 : int(height);
        for (int y = 5; y < lower; ++y)
            for (int x = 7; x < right; ++x)
                background[y * width + x].r += 11;
        presented.clear();
        refresh_part_sheet(&manager, 7, 5, right, lower);
        flush_sheet_damage_queue_now(&manager);
        if (small)
            assert(!g_sheet_frame.active && device.batches == batches_before);
        else
        {
            assert(g_sheet_frame.active && presented.empty());
            device.complete = true;
            for (unsigned i = 0; g_sheet_frame.active && i < 1000; ++i)
            {
                queue_worker = true;
                g2d_service();
                queue_worker = false;
                flush_sheet_damage_queue_now(&manager);
            }
            assert(!g_sheet_frame.active && device.batches > batches_before);
        }
        assert(presented.size() == 1);
        for (int y = 5; y < lower; ++y)
            for (int x = 7; x < right; ++x)
            {
                const size_t i = size_t(y) * width + x;
                assert(!std::memcmp(&composition[i], &background[i], sizeof(SHEET_BUFFER)));
                assert(!std::memcmp(&framebuffer[i], &background[i], sizeof(SHEET_BUFFER)));
            }
    }
    small_compose_policy = false;
    queue_worker = true;
    graphics_worker = false;
    assert(g_managed_compositor.close() == G2D_OK);
    device.remove();
}

static void test_gpu_direct_present_and_cpu_resync(uint32_t format)
{
    constexpr uint32_t width = 96, height = 64;
    direct_gpu_format = format;
    framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
    std::vector<SHEET_BUFFER> source(width * height, {42, 84, 126, 255});
    std::vector<SHEET_BUFFER> composition(width * height, {9, 8, 7, 6});
    FrameBufferConfig config = {framebuffer.data(), width, PixelFormat::kRGBR};
    SHEET sheet = {nullptr, source.data(), width, height, FixedSheetType, 0, 0, nullptr, 0};
    SHEET_INFO manager = {&sheet, composition.data(), width, height, {}, &config, 0};
    GraphicsDelayedDevice device;
    device.install();
    device.complete = true;
    graphics_worker = true;
    queue_worker = false;
    small_compose_policy = false;
    direct_gpu_policy = true;
    direct_gpu_present_calls = 0;
    presented.clear();
    measured_frames.clear();

    refresh_part_sheet(&manager, 0, 0, width, height);
    flush_sheet_damage_queue_now(&manager);
    for (unsigned i = 0; g_sheet_frame.active && i < 1000; ++i)
    {
        queue_worker = true;
        g2d_service();
        queue_worker = false;
        flush_sheet_damage_queue_now(&manager);
    }
    assert(!g_sheet_frame.active && direct_gpu_present_calls == 1);
    assert(presented.empty());
    assert(measured_frames.size() == 1 && measured_frames[0].full && !measured_frames[0].failed);
    for (const auto &pixel : composition) assert(pixel.r == 9 && pixel.g == 8 && pixel.b == 7 && pixel.a == 6);
    for (const auto &pixel : framebuffer) assert(pixel.r == 0xdd);
    assert(g_sheet_cpu_resync_needed && !g_sheet_damage_queue.pending);
    std::vector<SHEET_BUFFER> snapshot(width * height, {1, 2, 3, 4});
    pump_on_sleep = device.fail_download = true;
    assert(!copy_screen_snapshot(&manager, snapshot.data(), snapshot.size()));
    for (const auto &pixel : snapshot) assert(pixel.r == 1 && pixel.g == 2 && pixel.b == 3 && pixel.a == 4);
    device.fail_download = false;
    // This has not been presented and must never appear in the screenshot.
    source[0] = {92, 35, 17, 255};
    assert(copy_screen_snapshot(&manager, snapshot.data(), snapshot.size()));
    for (const auto &pixel : snapshot) assert(pixel.r == 42 && pixel.g == 84 && pixel.b == 126 && pixel.a == 255);
    assert(copy_screen_snapshot(&manager, snapshot.data(), snapshot.size()) && device.downloads == 2);
    for (const auto &pixel : composition) assert(pixel.r == 9 && pixel.g == 8 && pixel.b == 7 && pixel.a == 6);
    assert(g_sheet_cpu_resync_needed && !g_sheet_damage_queue.pending);
    assert(presented.empty() && direct_gpu_present_calls == 1);
    source[0] = {42, 84, 126, 255};
    pump_on_sleep = false;

    // A later CPU-visible path must rebuild the complete scene after the GPU
    // handoff instead of publishing a stale partial CPU canvas.
    direct_gpu_policy = false;
    refresh_part_sheet(&manager, 4, 5, 12, 13);
    flush_sheet_damage_queue_now(&manager);
    for (unsigned i = 0; g_sheet_frame.active && i < 1000; ++i)
    {
        queue_worker = true;
        g2d_service();
        queue_worker = false;
        flush_sheet_damage_queue_now(&manager);
    }
    assert(!g_sheet_frame.active && presented.size() == 1);
    assert(direct_gpu_present_calls == 1);
    assert(presented[0].x1 == 0 && presented[0].y1 == 0 && presented[0].x2 == int(width) &&
           presented[0].y2 == int(height));
    assert(!g_sheet_cpu_resync_needed);
    for (const auto &pixel : composition) assert(pixel.r == 42 && pixel.g == 84 && pixel.b == 126);
    for (const auto &pixel : framebuffer) assert(pixel.r == 42 && pixel.g == 84 && pixel.b == 126);
    assert(copy_screen_snapshot(&manager, snapshot.data(), snapshot.size()));
    assert(!std::memcmp(snapshot.data(), composition.data(), composition.size() * sizeof(SHEET_BUFFER)));

    // Recreate a direct frame, then exercise the application-triggered
    // synchronous refresh path and full-damage retry after a failed capture.
    direct_gpu_policy = true;
    refresh_sheet(&manager);
    flush_sheet_damage_queue_now(&manager);
    for (unsigned i = 0; g_sheet_frame.active && i < 1000; ++i)
    {
        queue_worker = true;
        g2d_service();
        queue_worker = false;
        flush_sheet_damage_queue_now(&manager);
    }
    assert(!g_sheet_frame.active && direct_gpu_present_calls == 2 && g_sheet_cpu_resync_needed);
    for (auto &pixel : source) pixel = {51, 102, 153, 255};
    graphics_worker = false;
    presented.clear();
    injected_mutations = 100;
    refresh_part_sheet(&manager, 4, 5, 12, 13);
    flush_sheet_damage_queue_now(&manager);
    assert(g_sheet_cpu_resync_needed && g_sheet_damage_queue.pending && presented.empty());
    pump_on_sleep = true;
    assert(copy_screen_snapshot(&manager, snapshot.data(), snapshot.size()));
    assert(snapshot[0].r == 42 && g_sheet_damage_queue.pending && presented.empty());
    pump_on_sleep = false;
    injected_mutations = 0;
    flush_sheet_damage_queue_now(&manager);
    assert(!g_sheet_cpu_resync_needed && !g_sheet_damage_queue.pending && presented.size() == 1);
    assert(presented[0].x1 == 0 && presented[0].y1 == 0 && presented[0].x2 == int(width) &&
           presented[0].y2 == int(height));
    for (const auto &pixel : composition) assert(pixel.r == 51 && pixel.g == 102 && pixel.b == 153);
    for (const auto &pixel : framebuffer) assert(pixel.r == 51 && pixel.g == 102 && pixel.b == 153);

    direct_gpu_policy = false;
    graphics_gpu_invalidate_composed_scene();
    graphics_worker = false;
    queue_worker = true;
    assert(g_managed_compositor.close() == G2D_OK);
    device.remove();
    direct_gpu_format = G2D_RGBA8888;
    std::printf("sheet GPU direct format=%u presents=2 cpu_full_resync=1 idle_capture_without_present=1\n", format);
}

static void test_gpu_retained_partial_damage()
{
    constexpr uint32_t width = 96, height = 64;
    direct_gpu_format = G2D_RGBA8888;
    framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
    std::vector<SHEET_BUFFER> source(width * height, {42, 84, 126, 255});
    std::vector<SHEET_BUFFER> composition(width * height, {9, 8, 7, 6});
    FrameBufferConfig config = {framebuffer.data(), width, PixelFormat::kRGBR};
    SHEET sheet = {nullptr, source.data(), width, height, FixedSheetType, 0, 0, nullptr, 0};
    SHEET_INFO manager = {&sheet, composition.data(), width, height, {}, &config, 0};
    GraphicsDelayedDevice device;
    device.install();
    device.complete = true;
    const G2DDisplayRegionOps display{
        {G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayRegionOps), inspect_device_present, nullptr},
        inspect_device_present_regions};
    assert(g2d_register_display(&device, &display.display) == G2D_OK);
    graphics_worker = true;
    queue_worker = false;
    direct_gpu_policy = inspect_direct_frame = true;
    direct_gpu_scene_busy = false;
    pump_on_sleep = false;
    g_sheet_cpu_resync_needed = false;
    direct_gpu_present_calls = 0;
    inspected_gpu_frame.clear();
    presented.clear();

    auto drain = [&] {
        for (unsigned i = 0; g_sheet_frame.active && i < 500; ++i)
        {
            queue_worker = true;
            g2d_service();
            queue_worker = false;
            flush_sheet_damage_queue_now(&manager);
        }
        assert(!g_sheet_frame.active && !device.downloads);
    };
    auto check_pixel = [&](uint32_t x, uint32_t y, G2DColor color) {
        assert(inspected_gpu_frame.size() == size_t(width) * height * 4);
        const size_t offset = (size_t(y) * width + x) * 4;
        assert(inspected_gpu_frame[offset] == color.r && inspected_gpu_frame[offset + 1] == color.g &&
               inspected_gpu_frame[offset + 2] == color.b && inspected_gpu_frame[offset + 3] == color.a);
    };

    refresh_part_sheet(&manager, 0, 0, width, height);
    flush_sheet_damage_queue_now(&manager);
    drain();
    assert(direct_gpu_present_calls == 1 && direct_gpu_scene && g_sheet_cpu_resync_needed);
    G2DSurface *retained_scene = direct_gpu_scene;
    check_pixel(30, 30, {42, 84, 126, 255});

    // Once the CPU mirror is stale, even tiny damage must patch the resident
    // scene instead of taking the generic small-rectangle CPU checkpoint.
    small_compose_policy = true;
    device.complete = false;
    const unsigned batches_before_busy = device.batches;
    direct_gpu_scene_busy = true;
    const G2DColor first_patch{213, 23, 47, 255};
    for (int y = 5; y < 13; ++y)
        for (int x = 4; x < 12; ++x)
            source[size_t(y) * width + x] = {first_patch.r, first_patch.g, first_patch.b, first_patch.a};
    refresh_part_sheet(&manager, 4, 5, 12, 13);
    flush_sheet_damage_queue_now(&manager);
    assert(g_sheet_frame.active && g_sheet_compose.waiting_gpu_scene);
    assert(sheet_gpu_work_pending());
    assert(g_sheet_compose.composed_rect.x1 == 4 && g_sheet_compose.composed_rect.y1 == 5 &&
           g_sheet_compose.composed_rect.x2 == 12 && g_sheet_compose.composed_rect.y2 == 13);
    assert(!device.active && device.batches == batches_before_busy && direct_gpu_present_calls == 1);
    assert(direct_gpu_scene == retained_scene && !device.downloads && presented.empty());
    direct_gpu_scene_busy = false;
    flush_sheet_damage_queue_now(&manager);
    assert(g_sheet_frame.active && !g_sheet_compose.waiting_gpu_scene && g_sheet_compose.retained_gpu &&
           g_sheet_compose.direct_gpu && direct_gpu_present_calls == 1);
    assert(g_sheet_frame.grouped_gpu && direct_gpu_group_reserved);
    assert(direct_gpu_scene == retained_scene && !device.downloads);
    for (unsigned i = 0; !device.active && i < 32; ++i)
    {
        queue_worker = true;
        g2d_service();
        queue_worker = false;
        if (!device.active) flush_sheet_damage_queue_now(&manager);
    }
    assert(device.active);
    // A different producer queues work behind the scene's last render batch.
    // The first synchronous present hits the occupied FIFO even though the
    // scene pixels are already complete. It must retry the same canvas.
    G2DFence *competing = nullptr;
    assert(g2d_submit_external([](void *) { return G2D_OK; }, nullptr, [](void *) {}, &competing) == G2D_OK);
    device.complete = true;
    queue_worker = true;
    g2d_service();
    queue_worker = false;
    assert(g2d_fence_poll(competing) == G2D_PENDING && !device.active);
    const unsigned executed = device.executed;
    for (unsigned retry = 0; retry < 3; ++retry)
    {
        flush_sheet_damage_queue_now(&manager);
        assert(g_sheet_frame.active && direct_gpu_group_reserved && g_sheet_frame.gpu_output == retained_scene);
        assert(device.executed == executed && direct_gpu_present_calls == 1 && presented.empty());
        check_pixel(5, 6, {42, 84, 126, 255});
    }
    drain();
    assert(g2d_fence_poll(competing) == G2D_OK && device.executed == executed);
    g2d_fence_release(competing);
    assert(direct_gpu_present_calls == 2 && direct_gpu_scene == retained_scene && g_sheet_cpu_resync_needed);
    assert(!direct_gpu_group_reserved && device.batches == batches_before_busy + 1);
    assert(inspected_regions.size() == 1 && inspected_regions[0].x == 4 && inspected_regions[0].y == 5 &&
           inspected_regions[0].width == 8 && inspected_regions[0].height == 8);
    assert(presented.empty() && framebuffer[30 * width + 30].r == 0xdd && !device.downloads);
    check_pixel(5, 6, first_patch);
    check_pixel(3, 6, {42, 84, 126, 255});
    check_pixel(30, 30, {42, 84, 126, 255});

    const G2DColor second_patch{13, 203, 71, 255};
    for (int y = 50; y < 58; ++y)
        for (int x = 80; x < 88; ++x)
            source[size_t(y) * width + x] = {second_patch.r, second_patch.g, second_patch.b, second_patch.a};
    refresh_part_sheet(&manager, 80, 50, 88, 58);
    // Submit a new scene's commands while another driver callback holds the
    // real executor. Once the callback retires, admit the unmodified batch.
    competing = nullptr;
    assert(g2d_submit_external(
               [](void *context) {
                   flush_sheet_damage_queue_now(static_cast<SHEET_INFO *>(context));
                   return G2D_OK;
               },
               &manager, [](void *) {}, &competing) == G2D_OK);
    queue_worker = true;
    g2d_service();
    queue_worker = false;
    assert(g2d_fence_poll(competing) == G2D_OK);
    g2d_fence_release(competing);
    assert(g_sheet_frame.active && g_sheet_compose.retained_gpu && device.executed == executed);
    drain();
    assert(direct_gpu_present_calls == 3 && direct_gpu_scene == retained_scene && g_sheet_cpu_resync_needed);
    assert(presented.empty() && !device.downloads);
    check_pixel(5, 6, first_patch);
    check_pixel(82, 52, second_patch);
    check_pixel(30, 30, {42, 84, 126, 255});

    // A Paint publication can queue the two footprints together.
    source[6 * width + 5] = {37, 51, 224, 255};
    source[52 * width + 82] = {241, 191, 77, 255};
    const G2DRect regions[] = {{5, 6, 1, 1}, {82, 52, 1, 1}};
    const unsigned batches_before_group = device.batches;
    const unsigned commands_before_group = device.executed;
    device.complete = false;
    hold_group_present = true;
    paint_output_diagnostics.clear();
    refresh_sheet_regions(&manager, regions, 2, 0, 0, 17, 124);
    assert(g_sheet_damage_queue.count == 2 && g_sheet_damage_queue.timing.requests == 1);
    flush_sheet_damage_queue_now(&manager);
    for (unsigned i = 0; i < 200 && !device.active; ++i)
    {
        queue_worker = true;
        g2d_service();
        queue_worker = false;
        flush_sheet_damage_queue_now(&manager);
        assert(g_sheet_frame.active && direct_gpu_group_reserved && direct_gpu_present_calls == 3);
        check_pixel(5, 6, first_patch);
        check_pixel(82, 52, second_patch);
    }
    assert(g_sheet_frame.next == 2 && !g_sheet_frame.gpu_output && device.active);
    assert(g_sheet_frame.diagnostics.ready_rects == 0);
    assert(device.batches == batches_before_group + 1 && device.count == 4);
    assert(device.executed == commands_before_group && direct_gpu_present_calls == 3 && !device.downloads);
    device.complete = true;
    for (unsigned i = 0; i < 200 && !g_sheet_frame.gpu_output; ++i)
    {
        queue_worker = true;
        g2d_service();
        queue_worker = false;
        flush_sheet_damage_queue_now(&manager);
    }
    assert(g_sheet_frame.active && g_sheet_frame.gpu_output == retained_scene);
    assert(sheet_gpu_work_pending());
    const unsigned rendered = device.executed;
    assert(rendered == commands_before_group + 4);
    flush_sheet_damage_queue_now(&manager);
    assert(g_sheet_frame.active && device.executed == rendered && direct_gpu_present_calls == 3);
    assert(paint_output_diagnostics.empty());
    hold_group_present = false;
    drain();
    assert(direct_gpu_present_calls == 4 && direct_gpu_scene == retained_scene && presented.empty() && !device.downloads);
    assert(device.executed == rendered && device.batches == batches_before_group + 1);
    assert(g_sheet_frame.diagnostics.compose_batches == 1 && g_sheet_frame.diagnostics.ready_rects == 2);
    assert(paint_output_diagnostics.size() == 1);
    assert(paint_output_diagnostics[0] ==
           "GFXPERF PAINT_OUTPUT session=17 token=124 requests=1 rects=2 pixels=2 "
           "ready=2 direct=2 batches=1 gpu=4 cpu=0 presents=1 fallback=0 ok=1\n");
    assert(!direct_gpu_group_reserved && inspected_regions.size() == 2);
    for (const auto &rect : regions)
        assert(std::count_if(inspected_regions.begin(), inspected_regions.end(), [&](const G2DRect &changed) {
            return changed.x == rect.x && changed.y == rect.y && changed.width == 1 && changed.height == 1;
        }) == 1);
    check_pixel(5, 6, {37, 51, 224, 255});
    check_pixel(82, 52, {241, 191, 77, 255});
    check_pixel(30, 30, {42, 84, 126, 255});

    // The two captures used the same scratch addresses with distinct colors.
    // Repeating both captures should find their own cached slots and pixels.
    const uint64_t uploads = g_managed_compositor.stats().uploads;
    refresh_sheet_regions(&manager, regions, 2, 0, 0);
    flush_sheet_damage_queue_now(&manager);
    drain();
    assert(direct_gpu_present_calls == 5 && device.batches == batches_before_group + 2);
    assert(g_managed_compositor.stats().uploads == uploads && direct_gpu_scene == retained_scene);
    check_pixel(5, 6, {37, 51, 224, 255});
    check_pixel(82, 52, {241, 191, 77, 255});

    // A rejected render in the second region invalidates the entire frame.
    // No completed display may be recorded for either captured region.
    device.reject_fill_x = 82;
    refresh_sheet_regions(&manager, regions, 2, 0, 0, 17, 125);
    flush_sheet_damage_queue_now(&manager);
    drain();
    assert(!direct_gpu_scene && !g_sheet_presented_gpu && !direct_gpu_group_reserved);
    assert(direct_gpu_present_calls == 5 && presented.empty() && g_sheet_damage_queue.count == 1);
    assert(g_sheet_frame.diagnostics.ready_rects == 0 && g_sheet_frame.diagnostics.compose_failures == 1 &&
           g_sheet_frame.diagnostics.compose_last_status == G2D_UNSUPPORTED);
    assert(paint_output_diagnostics.size() == 2);
    const auto &failed = paint_output_diagnostics[1];
    assert(sheet_frame_diagnostic_value(failed, "token") == 125 &&
           sheet_frame_diagnostic_value(failed, "ok") == 0 &&
           sheet_frame_diagnostic_value(failed, "presents") == 0);
    device.reject_fill_x = -1;
    small_compose_policy = false;
    flush_sheet_damage_queue_now(&manager);
    drain();
    small_compose_policy = true;
    assert(direct_gpu_present_calls == 6 && direct_gpu_scene);

    // A final display refusal leaves the previous complete output visible.
    // The only recovery queued is a full scene with both new pixels.
    source[6 * width + 5] = {17, 69, 142, 255};
    source[52 * width + 82] = {108, 63, 209, 255};
    region_present_status = G2D_UNSUPPORTED;
    refresh_sheet_regions(&manager, regions, 2, 0, 0);
    flush_sheet_damage_queue_now(&manager);
    drain();
    assert(!direct_gpu_scene && !g_sheet_presented_gpu && !direct_gpu_group_reserved);
    assert(direct_gpu_present_calls == 6 && presented.empty() && g_sheet_damage_queue.count == 1);
    const auto &rebuild = g_sheet_damage_queue.rects[0];
    assert(rebuild.x1 == 0 && rebuild.y1 == 0 && rebuild.x2 == width && rebuild.y2 == height);
    check_pixel(5, 6, {37, 51, 224, 255});
    check_pixel(82, 52, {241, 191, 77, 255});
    region_present_status = G2D_OK;
    small_compose_policy = false;
    flush_sheet_damage_queue_now(&manager);
    drain();
    small_compose_policy = true;
    assert(direct_gpu_present_calls == 7 && direct_gpu_scene);
    check_pixel(5, 6, {17, 69, 142, 255});
    check_pixel(82, 52, {108, 63, 209, 255});

    // Each capture fits the source pool on its own. Together the two captures
    // must drain a prefix and continue without reusing the previous inputs.
    constexpr size_t layer_count = 18;
    std::array<SHEET, layer_count> layers{};
    std::vector<SHEET_BUFFER> translucent(layer_count * width * height);
    const size_t sample_offsets[] = {6 * width + 5, 52 * width + 82};
    SHEET_BUFFER reference[] = {source[sample_offsets[0]], source[sample_offsets[1]]};
    for (size_t i = 0; i < layers.size(); ++i)
    {
        auto *pixels = translucent.data() + i * width * height;
        SHEET *front = i ? &layers[i - 1] : &sheet;
        SHEET *next = i + 1 < layers.size() ? &layers[i + 1] : nullptr;
        layers[i] = {front, pixels, width, height, FixedSheetType, 0, 0, next, 0};
        for (size_t r = 0; r < 2; ++r)
        {
            auto &pixel = pixels[sample_offsets[r]];
            pixel = {uint8_t(9 + 7 * i), uint8_t(27 + 123 * r), uint8_t(201 - 9 * i), uint8_t(37 + 8 * i)};
            G2DSurfaceView input{}, output{};
            assert(g2d_view_init_packed(&input, &pixel, 1, 1, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
            assert(g2d_view_init_packed(&output, &reference[r], 1, 1, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
            const G2DRect one{0, 0, 1, 1};
            assert(g2d_composite(&output, 0, 0, &input, &one, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        }
    }
    sheet.next = layers.data();
    const unsigned batches_before_pressure = device.batches;
    refresh_sheet_regions(&manager, regions, 2, 0, 0);
    flush_sheet_damage_queue_now(&manager);
    drain();
    assert(direct_gpu_present_calls == 8 && device.batches >= batches_before_pressure + 2);
    assert(g_sheet_frame.diagnostics.compose_batches == device.batches - batches_before_pressure);
    assert(g_sheet_frame.diagnostics.ready_rects == 2 && inspected_regions.size() == 2);
    for (size_t r = 0; r < 2; ++r)
    {
        const auto expected = reference[r];
        check_pixel(regions[r].x, regions[r].y, {expected.r, expected.g, expected.b, expected.a});
    }
    sheet.next = nullptr;
    std::puts("PASS two resident regions, one render batch and present, drained source pressure, zero readbacks, recovery");

    // Damage completely inside one immutable native client needs no CPU bytes
    // or recursive gate. Retire its window while the device still owns the job.
    SHEET *opaque = make_sheet(22, 20, 202);
    opaque->bx = 19;
    opaque->by = 18;
    opaque->front = &sheet;
    const G2DSurfaceDesc client_desc{20, 18, 20 * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    G2DSurface *client = nullptr;
    assert(g2d_surface_create(&client_desc, &client) == G2D_OK);
    G2DSurfaceMap client_map{};
    assert(g2d_cpu_begin(client, G2D_ACCESS_WRITE, &client_map) == G2D_OK);
    auto *client_pixels = static_cast<SHEET_BUFFER *>(client_map.view.pixels);
    std::fill_n(client_pixels, 20 * 18, SHEET_BUFFER{99, 118, 217, 255});
    client_pixels[6 * 20 + 5] = {58, 74, 161, 255};
    assert(g2d_cpu_end(&client_map, nullptr) == G2D_OK);
    auto *client_image = new GfxRetainedImage{client, 1};
    ++live_capture_images;
    lock_sheet_manager();
    sheet.next = opaque;
    ++manager.sheet_num;
    slots[0] = {opaque, opaque->buffer_generation, {client_image, {1, 2, 18, 15}, 2, 1, false}};
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    const unsigned gates_before = lifetime_acquisitions;
    const auto copied_before = copied_total;
    device.complete = false;
    device.reject_fill_x = 23; // Only the copy should reach the retained display.
    refresh_part_sheet(&manager, 23, 21, 36, 31);
    flush_sheet_damage_queue_now(&manager);
    for (unsigned i = 0; i < 200 && !device.active; ++i)
    {
        queue_worker = true;
        g2d_service();
        queue_worker = false;
        flush_sheet_damage_queue_now(&manager);
    }
    assert(g_sheet_frame.active && device.active && direct_gpu_group_reserved);
    assert(lifetime_acquisitions == gates_before && copied_total == copied_before);
    assert(device.count == 1 && device.commands[0].type == G2D_OP_BLIT);
    device.reject_fill_x = -1;
    g2d_surface_retain(client); // Reuse the same immutable pixels for the failed copy below.
    delete_sheet(&manager, opaque);
    device.complete = true;
    drain();
    assert(!live_capture_images && !device.downloads);
    check_pixel(25, 23, {58, 74, 161, 255});
    check_pixel(26, 23, {99, 118, 217, 255});
    check_pixel(22, 23, {42, 84, 126, 255});
    std::puts("PASS opaque GPU region and pending window deletion without CPU copy or lifetime gate");

    // Reject the only BLIT. Retire the failed canvas, keep the previous front
    // unchanged, then rebuild the whole scene with the current client.
    auto *retry_image = new GfxRetainedImage{client, 1};
    ++live_capture_images;
    lock_sheet_manager();
    slots[0] = {&sheet, sheet.buffer_generation, {retry_image, {1, 2, 18, 15}, 39, 34, false}};
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    const unsigned presents_before_rejection = direct_gpu_present_calls;
    const auto previous_front = inspected_gpu_frame;
    device.reject_blit_x = 41;
    refresh_part_sheet(&manager, 41, 36, 54, 46);
    flush_sheet_damage_queue_now(&manager);
    drain();
    assert(!direct_gpu_scene && !g_sheet_presented_gpu && !direct_gpu_group_reserved);
    assert(direct_gpu_present_calls == presents_before_rejection && inspected_gpu_frame == previous_front);
    assert(!g_sheet_frame.diagnostics.ready_rects && g_sheet_frame.diagnostics.compose_failures == 1 &&
           g_sheet_frame.diagnostics.compose_last_status == G2D_UNSUPPORTED);
    assert(g_sheet_damage_queue.count == 1 && retry_image->references == 1);
    const auto &retry = g_sheet_damage_queue.rects[0];
    assert(!retry.x1 && !retry.y1 && retry.x2 == width && retry.y2 == height);
    device.reject_blit_x = -1;
    small_compose_policy = false;
    flush_sheet_damage_queue_now(&manager);
    drain();
    small_compose_policy = true;
    assert(direct_gpu_present_calls == presents_before_rejection + 1 && direct_gpu_scene);
    check_pixel(43, 38, {58, 74, 161, 255});
    check_pixel(25, 23, {42, 84, 126, 255});
    lock_sheet_manager();
    auto *retired = window_gpu_detach_locked(&sheet);
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    assert(retired == retry_image);
    gfx_retained_image_release(retired);
    assert(!live_capture_images);
    std::puts("PASS rejected opaque BLIT retains front and rebuilds full scene");

    const G2DColor third_patch{91, 123, 17, 255};
    for (int y = 20; y < 28; ++y)
        for (int x = 20; x < 28; ++x)
            source[size_t(y) * width + x] = {third_patch.r, third_patch.g, third_patch.b, third_patch.a};
    direct_gpu_scene_busy = true;
    refresh_part_sheet(&manager, 20, 20, 28, 28);
    flush_sheet_damage_queue_now(&manager);
    assert(g_sheet_frame.active && g_sheet_compose.waiting_gpu_scene);
    direct_gpu_policy = false;
    direct_gpu_scene_busy = false;
    flush_sheet_damage_queue_now(&manager);
    assert(!g_sheet_frame.active && !g_sheet_compose.waiting_gpu_scene);
    assert(g_sheet_compose.composed_rect.x1 == 0 && g_sheet_compose.composed_rect.y1 == 0 &&
           g_sheet_compose.composed_rect.x2 == int(width) && g_sheet_compose.composed_rect.y2 == int(height));
    assert(!g_sheet_cpu_resync_needed && presented.size() == 1 && framebuffer[22 * width + 22].r == third_patch.r);

    graphics_gpu_invalidate_composed_scene();
    small_compose_policy = false;
    direct_gpu_scene_busy = false;
    direct_gpu_policy = inspect_direct_frame = graphics_worker = false;
    g_sheet_cpu_resync_needed = false;
    queue_worker = true;
    assert(g_managed_compositor.close() == G2D_OK);
    device.remove();
    std::puts("sheet retained GPU damage: same scene, disjoint local updates, outside pixels preserved, zero downloads PASS");
}

static void test_full_gpu_repaint_while_present_is_busy()
{
    constexpr uint32_t width = 192, height = 112;
    const G2DRect layer{11, 7, 160, 93};
    const SHEET_BUFFER original{19, 41, 73, 255}, updated{121, 27, 193, 255};
    framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
    std::vector<SHEET_BUFFER> source(layer.width * layer.height, original), composition(width * height);
    FrameBufferConfig config{framebuffer.data(), width, PixelFormat::kRGBR};
    SHEET sheet{nullptr, source.data(), layer.width, layer.height, FixedSheetType, layer.x, layer.y, nullptr, 0};
    SHEET_INFO manager{&sheet, composition.data(), width, height, {}, &config, 0};
    GraphicsDelayedDevice device;
    device.install();
    device.complete = true;
    const G2DDisplayRegionOps display{
        {G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayRegionOps), inspect_device_present, nullptr},
        inspect_device_present_regions};
    assert(g2d_register_display(&device, &display.display) == G2D_OK);
    graphics_worker = direct_gpu_policy = inspect_direct_frame = full_composition_policy = true;
    queue_worker = false;
    direct_gpu_present_calls = 0;
    presented.clear();
    record_surface_descriptions = true;
    surface_descriptions.clear();
    auto step = [&] {
        queue_worker = true;
        g2d_service();
        queue_worker = false;
        flush_sheet_damage_queue_now(&manager);
    };
    auto repaint = [&] {
        refresh_part_sheet(&manager, 0, 0, width, height);
        flush_sheet_damage_queue_now(&manager);
    };
    auto check = [&](const SHEET_BUFFER &color) {
        assert(inspected_gpu_frame.size() == size_t(width) * height * sizeof(color));
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                const bool inside = x >= uint32_t(layer.x) && x < layer.x + layer.width &&
                                    y >= uint32_t(layer.y) && y < layer.y + layer.height;
                const SHEET_BUFFER expected = inside ? color : SHEET_BUFFER{};
                const size_t offset = (size_t(y) * width + x) * sizeof(expected);
                assert(std::memcmp(inspected_gpu_frame.data() + offset, &expected, sizeof(expected)) == 0);
            }
    };

    repaint();
    for (int i = 0; g_sheet_frame.active && i < 64; ++i) step();
    assert(!g_sheet_frame.active && !full_composition_active && direct_gpu_present_calls == 1);
    check(original);
    auto *previous = direct_gpu_scene;
    const auto batches = device.batches;
    direct_gpu_scene_busy = true;
    std::fill(source.begin(), source.end(), updated);
    repaint();
    assert(g_sheet_compose.direct_gpu && full_composition_active);
    for (int i = 0; !g_sheet_compose.ready_gpu && g_sheet_frame.active && i < 64; ++i) step();
    assert(g_sheet_frame.active && g_sheet_compose.ready_gpu && g_sheet_compose.ready_gpu != previous);
    assert(sheet_gpu_work_pending());
    assert(full_composition_active && direct_gpu_scene == previous && g_sheet_presented_gpu == previous);
    assert(device.batches == batches + 1 && !device.downloads && presented.empty() && direct_gpu_present_calls == 1);
    check(original);

    direct_gpu_scene_busy = false;
    for (int i = 0; g_sheet_frame.active && i < 64; ++i) step();
    assert(!g_sheet_frame.active && !full_composition_active && direct_gpu_present_calls == 2);
    assert(!sheet_gpu_work_pending());
    assert(direct_gpu_scene != previous && g_sheet_presented_gpu == direct_gpu_scene);
    assert(device.batches == batches + 1 && !device.downloads && presented.empty());
    check(updated);
    assert(device.executed == 4); // One full clear and one layer per repaint.
    record_surface_descriptions = false;
    const auto host_canvases = std::count_if(surface_descriptions.begin(), surface_descriptions.end(),
        [&](const G2DSurfaceDesc &desc) { return desc.width == width && desc.height == height; });
    surface_descriptions.clear();
    if (host_canvases)
        std::fprintf(stderr, "full desktop repaint allocated %td CPU canvases\n", host_canvases);
    assert(!host_canvases);
    std::vector<SHEET_BUFFER> snapshot(width * height);
    pump_on_sleep = true;
    assert(copy_screen_snapshot(&manager, snapshot.data(), snapshot.size()));
    pump_on_sleep = false;
    assert(device.downloads == 1 &&
           std::memcmp(snapshot.data(), inspected_gpu_frame.data(), inspected_gpu_frame.size()) == 0);
    sheet_set_presented_gpu(nullptr);
    graphics_gpu_invalidate_composed_scene();
    full_composition_policy = direct_gpu_policy = inspect_direct_frame = graphics_worker = false;
    g_sheet_cpu_resync_needed = false;
    queue_worker = true;
    assert(g_managed_compositor.close() == G2D_OK);
    device.remove();
    std::puts("PASS full desktop repaint: independent GPU canvas, zero CPU canvases, exact scanout and screenshot");
}

static void test_accelerated_frame_cadence()
{
    constexpr uint32_t width = 8, height = 8;
    framebuffer.assign(width * height, {});
    std::vector<SHEET_BUFFER> source(width * height, {1, 2, 3, 255});
    std::vector<SHEET_BUFFER> composition(width * height);
    FrameBufferConfig config = {framebuffer.data(), width, PixelFormat::kRGBR};
    SHEET sheet = {nullptr, source.data(), width, height, FixedSheetType, 0, 0, nullptr, 0};
    SHEET_INFO manager = {&sheet, composition.data(), width, height, {}, &config, 0};

    const uint64_t start = nanoTime() + 1000000000ULL;
    graphics_worker = direct_gpu_policy = true;
    presented.clear();
    fixed_time_ns = start - 4000000;
    flush_sheet_damage_queue(&manager);
    fixed_time_ns = start;
    refresh_sheet(&manager);
    flush_sheet_damage_queue(&manager);
    assert(presented.size() == 1); // The previous empty poll leaves this frame ready to start.
    for (uint64_t offset = 4000000; offset < 1000000000ULL; offset += 4000000)
    {
        fixed_time_ns = start + offset;
        refresh_sheet(&manager);
        flush_sheet_damage_queue(&manager);
    }
    // A 250 Hz worker has 4 ms between polls. Advancing from the actual
    // start on every frame would stretch 8.33 ms to 12 ms on this schedule.
    assert(presented.size() == 120);

    direct_gpu_policy = false;
    presented.clear();
    for (uint64_t offset = 0; offset < 1000000000ULL; offset += 4000000)
    {
        fixed_time_ns = start + 2000000000ULL + offset;
        refresh_sheet(&manager);
        flush_sheet_damage_queue(&manager);
    }
    assert(presented.size() == 60);
    assert(!g_sheet_frame.active);
    flush_sheet_damage_queue_now(&manager);
    assert(!g_sheet_damage_queue.pending);

    fixed_time_ns = 0;
    graphics_worker = false;
}

static void test_pending_gpu_frame_retains_capture_and_publication()
{
    constexpr uint32_t width = 96, height = 64;
    framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
    std::vector<SHEET_BUFFER> source(width * height, {16, 32, 48, 255});
    std::vector<SHEET_BUFFER> composition(width * height), capture(width * height);
    FrameBufferConfig config = {framebuffer.data(), width, PixelFormat::kRGBR};
    SHEET sheet = {nullptr, source.data(), width, height, FixedSheetType, 0, 0, nullptr, 0};
    SHEET_INFO manager = {&sheet, composition.data(), width, height, {}, &config, 0};
    GraphicsDelayedDevice device;
    device.install();
    graphics_worker = true;
    queue_worker = false; // The product input worker cannot execute device callbacks.
    presented.clear();
    sheet_frame_diagnostics.clear();
    const auto sleeps_before = queue_sleeps;
    refresh_part_sheet(&manager, 2, 2, 10, 10);
    refresh_part_sheet(&manager, 80, 48, 88, 56);
    flush_sheet_damage_queue_now(&manager);
    assert(g_sheet_frame.active && g_sheet_compose.active && presented.empty());
    // A CPU recording budget can expire before any GPU work is submitted.
    // The outer worker must service input, then resume without an idle sleep.
    assert(sheet_cpu_work_pending() && !device.batches);
    assert(!sheet_gpu_work_pending());
    assert(!copy_screen_snapshot(&manager, capture.data(), capture.size()));

    // Input/application work may publish newer damage while the private old
    // snapshot is pending. A foreign forced flush must not replace its bytes.
    for (int y = 2; y < 10; ++y)
        for (int x = 2; x < 10; ++x) source[y * width + x] = {99, 88, 77, 255};
    refresh_part_sheet(&manager, 2, 2, 10, 10);
    graphics_worker = false;
    flush_sheet_damage_queue_now(&manager);
    graphics_worker = true;
    for (unsigned i = 0; i < 20; ++i)
    {
        queue_worker = true;
        g2d_service();
        queue_worker = false;
        flush_sheet_damage_queue_now(&manager);
        assert(g_sheet_frame.active && presented.empty() && framebuffer[2 * width + 2].r == 0xdd);
    }
    assert(device.active && device.batches == 1 && queue_sleeps == sleeps_before);
    device.complete = true;
    for (unsigned i = 0; g_sheet_frame.active && i < 200; ++i)
    {
        queue_worker = true;
        g2d_service();
        queue_worker = false;
        flush_sheet_damage_queue_now(&manager);
    }
    assert(!g_sheet_frame.active && !SheetIsRefreshing && presented.size() == 2);
    assert(sheet_frame_diagnostics.size() == 1);
    const std::string &diagnostic = sheet_frame_diagnostics.front();
    assert(diagnostic.find("requests=2 ") != std::string::npos);
    assert(diagnostic.find("rects=2 damage_px_sum=128") != std::string::npos);
    assert(diagnostic.find("selected_managed_async=2") != std::string::npos);
    assert(diagnostic.find("ready=2 published=2 present_calls=2 direct_api_ok=0") != std::string::npos);
    assert(diagnostic.find("fallback=0 fallback_status=0:0 compose_fail=0 compose_status=0 "
                           "publish_fail=0 publish_status=0 all_output_steps_ok=1") != std::string::npos);
    assert(sheet_frame_diagnostic_value(diagnostic, "request_span_us") > 0);
    assert(sheet_frame_diagnostic_value(diagnostic, "queue_us") > 0);
    assert(sheet_frame_diagnostic_value(diagnostic, "request_to_frame_done_us") > 0);
    assert(sheet_frame_diagnostic_value(diagnostic, "yield_non_cpu") > 0);
    assert(sheet_frame_diagnostic_value(diagnostic, "present_call_us") > 0);
    assert(diagnostic.find("pending_fences=") == std::string::npos &&
           diagnostic.find("request_to_output_us=") == std::string::npos);
    assert(framebuffer[2 * width + 2].r == 16 && framebuffer[48 * width + 80].r == 16);
    assert(framebuffer[30 * width + 40].r == 0xdd && g_sheet_damage_queue.pending);
    assert(copy_screen_snapshot(&manager, capture.data(), capture.size()));
    assert(capture[2 * width + 2].r == 16 && framebuffer[2 * width + 2].r == 16);
    assert(g_sheet_damage_queue.pending && presented.size() == 2);
    flush_sheet_damage_queue_now(&manager);
    for (unsigned i = 0; g_sheet_frame.active && i < 200; ++i)
    {
        queue_worker = true;
        g2d_service();
        queue_worker = false;
        flush_sheet_damage_queue_now(&manager);
    }
    assert(!g_sheet_frame.active && !g_sheet_damage_queue.pending && presented.size() == 3);
    assert(framebuffer[2 * width + 2].r == 99 && queue_sleeps == sleeps_before);
    queue_worker = true;
    graphics_worker = false;
    assert(g_managed_compositor.close() == G2D_OK);
    device.remove();
}

static void test_cpu_rectangles_return_to_input_before_publication()
{
    constexpr unsigned width = 512, height = 64, rectangles = 20;
    std::vector<SHEET_BUFFER> source(width * height, {33, 66, 99, 255});
    std::vector<SHEET_BUFFER> composition(width * height, {7, 8, 9, 10});
    framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
    SHEET sheet{nullptr, source.data(), width, height, FixedSheetType, 0, 0, nullptr, 0};
    FrameBufferConfig config{framebuffer.data(), width, PixelFormat::kRGBR};
    SHEET_INFO manager{&sheet, composition.data(), width, height, {}, &config, 1};
    graphics_worker = true;
    small_compose_policy = true;
    presented.clear();
    for (unsigned i = 0; i < rectangles; ++i)
        refresh_part_sheet(&manager, 2 + i * 24, 2, 10 + i * 24, 10);
    unsigned input_turns = 0;
    do
    {
        flush_sheet_damage_queue_now(&manager);
        if (g_sheet_frame.active)
        {
            assert(sheet_cpu_work_pending() && presented.empty());
            assert(g_sheet_frame.next == int(input_turns + 1));
            assert(!spin_depth && !lifetime_depth && irq_enabled);
            ++input_turns; // Input can run at this actual continuation boundary.
        }
        assert(input_turns < rectangles);
    } while (g_sheet_frame.active);
    assert(input_turns == rectangles - 1 && presented.size() == rectangles);
    assert(!sheet_cpu_work_pending());
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x)
        {
            bool touched = y >= 2 && y < 10 && x >= 2 && x < 10 + (rectangles - 1) * 24 && (x - 2) % 24 < 8;
            assert(framebuffer[y * width + x].r == (touched ? 33 : 0xdd));
        }
    small_compose_policy = false;
    graphics_worker = false;
    puts("PASS 20 CPU damage rectangles: 19 input turns, one complete publication, exact pixels");
}

static void test_retained_gpu_window_layer()
{
    constexpr uint32_t width = 192, height = 128;
    for (bool direct : {false, true})
    {
        GraphicsDelayedDevice device;
        device.install();
        device.complete = true;
        queue_worker = false;
        const G2DSurfaceDesc desc{160, 112, 160 * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        G2DSurface *surface = nullptr;
        assert(g2d_surface_create(&desc, &surface) == G2D_OK);
        const G2DCommand commands[] = {
            {sizeof(G2DCommand), G2D_OP_FILL, 0, surface, nullptr, {0, 0, 160, 112}, 0, 0, {111, 23, 47, 255}, 0},
            {sizeof(G2DCommand), G2D_OP_FILL, 0, surface, nullptr, {3, 4, 2, 2}, 0, 0, {222, 46, 94, 255}, 0}};
        G2DFence *fence = nullptr;
        assert(g2d_submit_device_frame(commands, 2, nullptr, 0, &fence) == G2D_OK);
        queue_worker = true;
        for (unsigned i = 0; g2d_fence_poll(fence) == G2D_PENDING && i < 100; ++i) g2d_service();
        assert(g2d_fence_poll(fence) == G2D_OK && !device.downloads);
        g2d_fence_release(fence);
        queue_worker = false;
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(surface, G2D_ACCESS_READ, &map) == G2D_BUSY);

        auto *image = new GfxRetainedImage{surface, 1};
        ++live_capture_images;
        SHEET *sheet = make_sheet(width, height, 16);
        sheet->buffer_generation = 5;
        lock_sheet_manager();
        slots[0] = {sheet, sheet->buffer_generation, {image, {2, 3, 144, 100}, 5, 6}};
        sheet_manager_note_mutation();
        unlock_sheet_manager();
        framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
        std::vector<SHEET_BUFFER> composition(width * height);
        FrameBufferConfig config{framebuffer.data(), width, PixelFormat::kRGBR};
        SHEET_INFO manager{sheet, composition.data(), width, height, {}, &config, 1};
        g_sheet_cpu_resync_needed = false;
        direct_gpu_policy = direct;
        graphics_worker = direct;
        inspect_direct_frame = direct;
        inspected_gpu_frame.clear();
        direct_gpu_present_calls = 0;
        pump_on_sleep = !direct;
        presented.clear();
        if (direct)
        {
            const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), inspect_device_present, nullptr};
            assert(g2d_register_display(&device, &display) == G2D_OK);
            device.complete = false;
        }
        refresh_sheet(&manager);
        flush_sheet_damage_queue_now(&manager);
        if (direct)
        {
            for (unsigned i = 0; i < 20; ++i)
            {
                queue_worker = true;
                g2d_service();
                queue_worker = false;
                flush_sheet_damage_queue_now(&manager);
            }
            assert(g_sheet_frame.active && device.active && !device.downloads && image->references == 2);
            assert(sheet_gpu_work_pending());
            uint64_t layer_pixels = 0;
            for (uint32_t i = 0; i < device.count; ++i)
                if (device.commands[i].type != G2D_OP_FILL)
                    layer_pixels += uint64_t(device.commands[i].rect.width) * device.commands[i].rect.height;
            // Only the six whole tiles under the cropped native client can be culled.
            assert(layer_pixels == uint64_t(width) * height + 144 * 100 - 96 * 64);
            // A pending frame owns the private GPU image independently of the
            // live window, its backing allocation and the registry reference.
            delete_sheet(&manager, sheet);
            assert(!manager.start && live_capture_images == 1);
            device.complete = true;
            for (unsigned i = 0; g_sheet_frame.active && i < 500; ++i)
            {
                queue_worker = true;
                g2d_service();
                queue_worker = false;
                flush_sheet_damage_queue_now(&manager);
            }
            assert(!g_sheet_frame.active && direct_gpu_present_calls == 1 && !device.downloads);
            assert(!live_capture_images && inspected_gpu_frame.size() == width * height * 4);
        }
        else
        {
            assert(!g_sheet_frame.active && device.downloads == 1 && live_capture_images == 1);
            delete_sheet(&manager, sheet);
            assert(!live_capture_images);
        }
        for (unsigned y = 0; y < height; ++y)
            for (unsigned x = 0; x < width; ++x)
            {
                SHEET_BUFFER pixel = framebuffer[y * width + x];
                if (direct) std::memcpy(&pixel, inspected_gpu_frame.data() + (y * width + x) * 4, 4);
                if (x >= 6 && x < 8 && y >= 7 && y < 9) assert(pixel.r == 222 && pixel.g == 46);
                else if (x >= 5 && x < 149 && y >= 6 && y < 106) assert(pixel.r == 111 && pixel.g == 23);
                else assert(pixel.r == 16 && pixel.g == 16);
            }
        direct_gpu_policy = inspect_direct_frame = graphics_worker = pump_on_sleep = false;
        g_sheet_cpu_resync_needed = false;
        queue_worker = true;
        assert(g_managed_compositor.close() == G2D_OK);
        device.remove();
    }
    puts("GPU window layers: occlusion, exact cropped CPU fallback, zero-download presentation and pending deletion PASS");
}

static void test_opaque_gpu_snapshot()
{
    constexpr int width = 14, height = 10;
    SHEET *bottom = make_sheet(width, height, 16), *window = make_sheet(10, 8, 199), *overlay = make_sheet(2, 2, 0);
    bottom->next = window;
    window->front = bottom;
    window->bx = 2;
    window->by = 1;
    window->next = overlay;
    overlay->front = window;
    overlay->bx = 6;
    overlay->by = 4;
    std::fill_n(static_cast<SHEET_BUFFER *>(overlay->buffer), 4, SHEET_BUFFER{93, 51, 217, 127});
    framebuffer.resize(width * height);
    std::vector<SHEET_BUFFER> composition(width * height);
    FrameBufferConfig config{framebuffer.data(), width, PixelFormat::kRGBR};
    SHEET_INFO manager{bottom, composition.data(), width, height, {}, &config, 3};

    // The nonzero source crop and client inset differ. Alpha zero must be
    // ignored for an external opaque image, but reveal the desktop for paint.
    queue_worker = false;
    g_sheet_cpu_resync_needed = false;
    const G2DSurfaceDesc desc{10, 6, 10 * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    G2DSurface *surface = nullptr;
    G2DSurfaceMap map{};
    assert(g2d_surface_create(&desc, &surface) == G2D_OK);
    assert(g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &map) == G2D_OK);
    for (unsigned y = 0; y < 6; ++y)
        for (unsigned x = 0; x < 10; ++x)
            static_cast<SHEET_BUFFER *>(map.view.pixels)[y * 10 + x] = {uint8_t(70 + x), uint8_t(90 + y), 31, 0};
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    auto *image = new GfxRetainedImage{surface, 1};
    ++live_capture_images;
    lock_sheet_manager();
    slots[0] = {window, window->buffer_generation, {image, {1, 1, 6, 4}, 2, 2, false}};
    sheet_manager_note_mutation();
    unlock_sheet_manager();

    enum class Client { Opaque, Transparent, Stale };
    const auto check = [&](int left, int right, size_t expected_count, size_t cpu_pixels, Client client) {
        size_t count, bytes, captured;
        uint64_t gen;
        assert(calculate_sheet_snapshot_size(&manager, left, 3, right, 7, &count, &bytes, &gen));
        assert(count == expected_count && bytes == cpu_pixels * sizeof(SHEET_BUFFER));
        std::vector<compose_entry> entries(count);
        std::vector<SHEET_BUFFER> pixels(cpu_pixels);
        const size_t before = copied_total;
        const unsigned references = image->references;
        assert(capture_sheet_snapshot(&manager, left, 3, right, 7, gen, entries.data(), count,
                                      bytes ? pixels.data() : nullptr, bytes, &captured));
        assert(captured == count && copied_total - before == bytes);
        assert(image->references == references + 1);
        for (auto &entry : entries) window_gpu_release_layer(&entry.gpu);
        assert(image->references == references);

        // A single current opaque client is the only admissible fast path.
        const auto damage = snapshot_damage_rect(left, 3, right, 7);
        compose_entry only{};
        {
            WindowLifetimeGuard transaction;
            assert(!capture_opaque_gpu_snapshot(&manager, damage, &only));
            assert(!only.gpu.image && image->references == references);
        }
        const bool fast = capture_opaque_gpu_snapshot(&manager, damage, &only);
        assert(fast == (count == 1 && !bytes) && !spin_depth && irq_enabled);
        if (fast)
        {
            assert(only.gpu.image == image && image->references == references + 1);
            assert(only.gpu.source.x == 1 && only.gpu.source.y == 1 && only.bx == 4 && only.by == 3);
            assert(only.copy_x == left - 4 && !only.copy_y && only.copy_width == right - left && only.copy_height == 4);
            window_gpu_release_layer(&only.gpu);
        }
        assert(image->references == references);

        // Exercise actual materialization and blending, including the zero-byte
        // snapshot. Check all screen pixels so a widened damage rect also fails.
        std::fill(framebuffer.begin(), framebuffer.end(), SHEET_BUFFER{9, 8, 7, 6});
        auto expected = framebuffer;
        for (int y = 3; y < 7; ++y)
            for (int x = left; x < right; ++x)
            {
                SHEET_BUFFER result{uint8_t(70 + x - 4 + 1), uint8_t(90 + y - 3 + 1), 31, 255};
                if (client == Client::Transparent) result = {16, 16, 16, 255};
                if (x < 4 || client == Client::Stale) result = {199, 199, 199, 255};
                if (window->next == overlay && x >= 6 && x < 8 && y >= 4 && y < 6)
                {
                    result.r = (93 * 127 + result.r * 128) >> 8;
                    result.g = (51 * 127 + result.g * 128) >> 8;
                    result.b = (217 * 127 + result.b * 128) >> 8;
                }
                expected[y * width + x] = result;
            }
        assert(sheet_flush_try_begin());
        assert(refresh_part_sheet_compose(&manager, left, 3, right, 7));
        sheet_flush_end();
        assert(!std::memcmp(framebuffer.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)));
        assert(image->references == references);
    };

    check(8, 10, 1, 0, Client::Opaque); // Cropped client only, no CPU storage.
    check(4, 10, 2, 4, Client::Opaque); // Only the translucent overlay survives.
    check(3, 10, 4, 28 + 28 + 4, Client::Opaque); // One column of the CPU border is exposed.
    lock_sheet_manager();
    slots[0].layer.preserve_alpha = true;
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    check(4, 10, 3, 24 + 4, Client::Transparent);
    lock_sheet_manager();
    slots[0].layer.preserve_alpha = false;
    slots[0].layer.recover_on_loss = true;
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    check(4, 10, 4, 24 + 24 + 4, Client::Opaque); // A recoverable image can disappear during readback.

    // Both images fully cover the damage. Reordering the overlay after the
    // final CPU copy must reject this snapshot, including the retained image.
    lock_sheet_manager();
    slots[0].layer.recover_on_loss = false;
    slots[1] = {bottom, bottom->buffer_generation, {image, {3, 1, 6, 4}, 4, 3, false}};
    gfx_retained_image_retain(image);
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    size_t count, bytes, captured;
    uint64_t gen;
    assert(calculate_sheet_snapshot_size(&manager, 4, 3, 10, 7, &count, &bytes, &gen));
    compose_entry entries[2]{};
    SHEET_BUFFER pixels[4]{};
    assert(count == 2 && bytes == sizeof(pixels));
    after_copy_unlock = [&] {
        lock_sheet_manager();
        bottom->next = overlay;
        overlay->front = bottom;
        overlay->next = window;
        window->front = overlay;
        window->next = nullptr;
        sheet_manager_note_mutation();
        unlock_sheet_manager();
    };
    assert(!capture_sheet_snapshot(&manager, 4, 3, 10, 7, gen, entries, count, pixels, bytes, &captured));
    assert(!captured && !after_copy_unlock && entries[0].gpu.image == image && entries[0].gpu.source.x == 1);
    window_gpu_release_layer(&entries[0].gpu);
    assert(image->references == 2);
    check(4, 10, 1, 0, Client::Opaque); // The upper image wins, even over a second opaque image.
    lock_sheet_manager();
    ++window->buffer_generation;
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    check(4, 10, 3, 4 + 24, Client::Stale); // Only the lower image remains eligible.

    // Revalidate, retain the top image, then retire both registry references.
    lock_sheet_manager();
    slots[0].generation = window->buffer_generation;
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    compose_entry pinned{};
    assert(capture_opaque_gpu_snapshot(&manager, {4, 3, 6, 4}, &pinned));
    assert(image->references == 3 && pinned.gpu.source.x == 1);
    delete_sheet(&manager, window);
    delete_sheet(&manager, overlay);
    delete_sheet(&manager, bottom);
    assert(image->references == 1 && pinned.gpu.image == image && pinned.gpu.source.x == 1);
    assert(gfx_retained_image_surface(pinned.gpu.image) == surface);
    window_gpu_release_layer(&pinned.gpu);
    assert(!live_capture_images);
    queue_worker = true;
    puts("PASS opaque GPU snapshot bytes, clipped pixels, overlay reorder, stale and recoverable layers");
}

static void test_framed_gpu_snapshot_volume()
{
    // The game client, its stale CPU backing and the desktop share the
    // same damage bounds. A file manager is fully behind the client.
    constexpr int x = 108, y = 123, width = 854, height = 480;
    SHEET *desktop = make_sheet(1280, 768, 1), *files = make_sheet(800, 450, 4);
    SHEET *window = make_sheet(width + 14, height + 28, 7);
    desktop->next = files;
    files->front = desktop;
    files->next = window;
    window->front = files;
    files->bx = x;
    files->by = y;
    window->bx = x - 7;
    window->by = y - 22;
    SHEET_INFO manager{desktop, nullptr, 1280, 768, {}, nullptr, 3};
    G2DSurface *surface = nullptr;
    const G2DSurfaceDesc desc{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    assert(g2d_surface_create(&desc, &surface) == G2D_OK);
    auto *image = new GfxRetainedImage{surface, 1};
    ++live_capture_images;
    for (bool recoverable : {true, false})
    {
        lock_sheet_manager();
        slots[0] = {window, window->buffer_generation, {image, {0, 0, width, height}, 7, 22, false, recoverable}};
        sheet_manager_note_mutation();
        unlock_sheet_manager();
        size_t count, bytes, captured;
        uint64_t generation;
        assert(calculate_sheet_snapshot_size(&manager, x, y, x + width, y + height, &count, &bytes, &generation));
        const size_t full_bytes = (2 * width * height + 800 * 450) * sizeof(SHEET_BUFFER);
        assert(count == (recoverable ? 4 : 1) && bytes == (recoverable ? full_bytes : 0));
        compose_entry entries[4]{};
        std::vector<SHEET_BUFFER> pixels(bytes / sizeof(SHEET_BUFFER));
        const size_t before = copied_total;
        assert(capture_sheet_snapshot(&manager, x, y, x + width, y + height, generation, entries, count,
                                      bytes ? pixels.data() : nullptr, bytes, &captured));
        assert(captured == count && copied_total - before == bytes);
        const auto &client = entries[count - 1];
        assert(client.gpu.image == image && image->references == 2 && !client.buffer);
        assert(client.bx == x && client.by == y && client.copy_width == width && client.copy_height == height);
        window_gpu_release_layer(&entries[count - 1].gpu);
        assert(image->references == 1);
    }
    delete_sheet(&manager, window);
    delete_sheet(&manager, files);
    delete_sheet(&manager, desktop);
    assert(!live_capture_images);
}

static void test_native_alpha_gpu_window_layer()
{
    constexpr uint32_t width = 192, height = 128;
    for (unsigned path = 0; path < 5; ++path)
        for (bool peek_enabled : {false, true})
        {
            GraphicsDelayedDevice device;
            const bool direct = path >= 2, device_peek = path >= 3, rejected = path == 4 && peek_enabled;
            device.install(G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE |
                           (device_peek ? G2D_CAP_PEEK_MASK : 0));
            device.complete = true;
            device.reject_peek_resolve = rejected;
            queue_worker = false;
            pump_on_sleep = true;
            const G2DSurfaceDesc desc{96, 80, 96 * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
            G2DSurface *surface = nullptr;
            assert(g2d_surface_create(&desc, &surface) == G2D_OK);
            const uint8_t alphas[] = {0, 1, 127, 254, 255, 64, 128, 255};
            G2DCommand commands[8]{};
            for (unsigned i = 0; i < 8; ++i)
                commands[i] = {sizeof(G2DCommand), G2D_OP_FILL, 0, surface, nullptr,
                               {int32_t(i * 12), 0, 12, 80}, 0, 0, {111, 23, 47, alphas[i]}, 0};
            G2DFence *fence = nullptr;
            assert(g2d_submit_device_frame(commands, 8, nullptr, 0, &fence) == G2D_OK);
            assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS) == G2D_OK && !device.downloads);
            g2d_fence_release(fence);

            auto *image = new GfxRetainedImage{surface, 1};
            ++live_capture_images;
            SHEET *bottom = make_sheet(width, height, 16), *sheet = make_sheet(96, 88, 199);
            SHEET *fixed = make_sheet(23, 12, 0), *opaque = make_sheet(5, 3, 227);
            bottom->next = sheet;
            sheet->front = bottom;
            sheet->bx = 7;
            sheet->by = 5;
            sheet->type = 1; // Ordinary nonfixed window participates in Peek coverage.
            sheet->next = fixed;
            fixed->front = sheet;
            fixed->bx = 8;
            fixed->by = 13;
            fixed->type = FixedSheetType;
            fixed->next = opaque;
            opaque->front = fixed;
            opaque->bx = 18;
            opaque->by = 15;
            auto *background = static_cast<SHEET_BUFFER *>(bottom->buffer);
            for (uint32_t y = 11; y < 31; ++y)
                for (uint32_t x = 12; x < 24; ++x)
                    background[y * width + x] = {};
            auto *fixed_pixels = static_cast<SHEET_BUFFER *>(fixed->buffer);
            for (uint32_t y = 0; y < fixed->height; ++y)
                for (uint32_t x = 0; x < fixed->width; ++x)
                    fixed_pixels[y * fixed->width + x] = {91, 7, 131, uint8_t(y < 3 ? 255 : 127)};
            GfxRetainedImage *retired = nullptr;
            lock_sheet_manager();
            assert(window_gpu_publish_paint_locked(sheet, {image, {2, 3, 80, 70}, 5, 6, true}, &retired));
            // External GPU windows declare opaque content even when the
            // stored alpha byte is arbitrary.
            slots[1] = {opaque, opaque->buffer_generation, {image, {4, 3, 5, 3}, 0, 0, false}};
            gfx_retained_image_retain(image);
            sheet_manager_note_mutation();
            unlock_sheet_manager();
            assert(!retired);
            gfx_retained_image_release(image);
            framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
            std::vector<SHEET_BUFFER> composition(width * height), peek(width * height);
            for (uint32_t y = 0; y < height; ++y)
                for (uint32_t x = 0; x < width; ++x)
                    peek[y * width + x] = {uint8_t(x * 13), uint8_t(y * 17), 53, alphas[(x + y) % 8]};
            std::vector<uint8_t> signs(width * height, 0xcd);
            FrameBufferConfig config{framebuffer.data(), width, PixelFormat::kRGBR};
            SHEET_INFO manager{bottom, composition.data(), width, height,
                               {peek.data(), signs.data(), peek_enabled}, &config, 4};
            // The native alpha client replaces stale CPU pixels. The opaque
            // image covers only part of this full-screen damage, so its CPU
            // layer and the sheets below it remain in the snapshot.
            const size_t cpu_snapshot_bytes =
                (width * height + 96 * 88 - 80 * 70 + 23 * 12 + 5 * 3) * sizeof(SHEET_BUFFER);
            const size_t native_readback_bytes = (80 * 70 + 5 * 3) * sizeof(SHEET_BUFFER);
            size_t count, bytes;
            uint64_t generation;
            assert(calculate_sheet_snapshot_size(&manager, 0, 0, width, height, &count, &bytes, &generation));
            assert(count == 9 && bytes == cpu_snapshot_bytes);

            SHEET_INFO client_only = manager;
            client_only.start = sheet; // This part of the client misses both upper sheets.
            assert(calculate_sheet_snapshot_size(&client_only, 26, 11, 30, 13, &count, &bytes, &generation));
            assert(count == 1 && bytes == 0);
            compose_entry client{};
            size_t captured = 0;
            assert(capture_sheet_snapshot(&client_only, 26, 11, 30, 13, generation, &client, 1, nullptr, 0, &captured));
            assert(captured == 1 && client.gpu.image == image && !client.buffer);
            window_gpu_release_layer(&client.gpu);

            // Force one lazy growth on the fallback or legacy Peek paths.
            test_free(g_compose_pixels);
            g_compose_pixels = nullptr;
            g_compose_pixel_capacity = 0;
            g_sheet_cpu_resync_needed = false;
            direct_gpu_policy = direct;
            peek_mask_policy = device_peek;
            graphics_worker = path != 0;
            inspect_direct_frame = direct;
            inspected_gpu_frame.clear();
            direct_gpu_present_calls = 0;
            presented.clear();
            if (direct)
            {
                const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), inspect_device_present, nullptr};
                assert(g2d_register_display(&device, &display) == G2D_OK);
            }
            const auto drain = [&] {
                for (unsigned turn = 0; turn < 500; ++turn)
                {
                    flush_sheet_damage_queue_now(&manager);
                    queue_worker = true;
                    g2d_service();
                    queue_worker = false;
                    if (!g_sheet_frame.active && !g_sheet_damage_queue.pending) break;
                }
                assert(!g_sheet_frame.active && !g_sheet_damage_queue.pending);
            };
            refresh_sheet(&manager);
            drain();
            const bool presented_on_gpu = direct && !rejected;
            const size_t readback_bytes = path == 0 || rejected ? native_readback_bytes
                                        : peek_enabled && !device_peek ? 80 * 70 * sizeof(SHEET_BUFFER) : 0;
            assert(g_compose_pixel_capacity == cpu_snapshot_bytes + readback_bytes);
            if (presented_on_gpu)
                assert(direct_gpu_present_calls == 1 && inspected_gpu_frame.size() == width * height * 4);
            else
                assert(!direct_gpu_present_calls && device.downloads >= 1);
            // Independent integer oracle: the native image REPLACES the old
            // CPU client. Alpha zero reveals the lower sheet, never stale 199.
            const auto compare = [&] {
                for (unsigned y = 0; y < height; ++y)
                    for (unsigned x = 0; x < width; ++x)
                    {
                        SHEET_BUFFER expected = background[y * width + x];
                        const auto blend = [&](SHEET_BUFFER over) {
                            const unsigned alpha = over.a, inverse = 255 - alpha;
                            expected.r = (over.r * alpha + expected.r * inverse) >> 8;
                            expected.g = (over.g * alpha + expected.g * inverse) >> 8;
                            expected.b = (over.b * alpha + expected.b * inverse) >> 8;
                        };
                        bool masked = false;
                        const unsigned client_x = unsigned(sheet->bx) + 5, client_y = unsigned(sheet->by) + 6;
                        const bool client = x >= client_x && x < client_x + 80 && y >= client_y && y < client_y + 70;
                        if (client)
                        {
                            const uint8_t alpha = alphas[(x - client_x + 2) / 12];
                            if (alpha == 255) expected = {111, 23, 47, 255};
                            else if (alpha) { blend({111, 23, 47, alpha}); masked = true; }
                        }
                        else if (x >= unsigned(sheet->bx) && x < unsigned(sheet->bx) + sheet->width &&
                                 y >= unsigned(sheet->by) && y < unsigned(sheet->by) + sheet->height)
                            expected = {199, 199, 199, 255};
                        if (x >= 8 && x < 31 && y >= 13 && y < 25)
                        {
                            const auto over = fixed_pixels[(y - 13) * fixed->width + x - 8];
                            if (over.a == 255) { expected = over; masked = false; }
                            else blend(over);
                        }
                        if (x >= 18 && x < 23 && y >= 15 && y < 18)
                        {
                            expected = {111, 23, 47, 255};
                            masked = false;
                        }
                        if (peek_enabled && masked) blend(peek[y * width + x]);
                        SHEET_BUFFER actual = framebuffer[y * width + x];
                        if (presented_on_gpu) std::memcpy(&actual, inspected_gpu_frame.data() + (y * width + x) * 4, 4);
                        assert(actual.r == expected.r && actual.g == expected.g && actual.b == expected.b);
                        if (device_peek && peek_enabled && !rejected) assert(actual.a == expected.a);
                    }
            };
            compare();
            if (device_peek && peek_enabled && !rejected)
            {
                assert(!device.downloads && direct_gpu_scene);
                G2DSurface *retained = direct_gpu_scene;
                for (uint32_t y = 19; y < 27; ++y)
                    for (uint32_t x = 13; x < 24; ++x)
                        background[y * width + x] = {17, 71, 211, 255};
                refresh_part_sheet(&manager, 13, 19, 24, 27);
                drain();
                compare();
                assert(!device.downloads && direct_gpu_present_calls == 2 && direct_gpu_scene == retained);
                assert(std::all_of(signs.begin(), signs.end(), [](uint8_t value) { return value == 0xcd; }));
                lock_sheet_manager();
                sheet->bx += 12;
                sheet->by += 9;
                sheet_manager_note_mutation();
                unlock_sheet_manager();
                refresh_part_sheet(&manager, 7, 5, sheet->bx + sheet->width, sheet->by + sheet->height);
                drain();
                compare();
                assert(!device.downloads && direct_gpu_present_calls == 3 && direct_gpu_scene == retained);
                assert(std::all_of(signs.begin(), signs.end(), [](uint8_t value) { return value == 0xcd; }));
                puts("PASS device Peek and retained window move: exact RGBA, zero downloads, CPU mask untouched");
            }
            else if (presented_on_gpu)
                assert(device.downloads == (peek_enabled ? 1U : 0U));
            // Capturing/compositing may clear a private snapshot, never live backing.
            for (unsigned i = 0; i < sheet->width * sheet->height; ++i)
                assert(static_cast<SHEET_BUFFER *>(sheet->buffer)[i].r == 199);
            delete_sheet(&manager, opaque);
            delete_sheet(&manager, fixed);
            delete_sheet(&manager, sheet);
            delete_sheet(&manager, bottom);
            assert(!live_capture_images);
            peek_mask_policy = direct_gpu_policy = inspect_direct_frame = graphics_worker = pump_on_sleep = false;
            g_sheet_cpu_resync_needed = false;
            queue_worker = true;
            assert(g_managed_compositor.close() == G2D_OK);
            device.remove();
        }
    puts("PASS native clients omit stale CPU pixels and reserve readback storage only when needed");
}

static void test_cpu_frame_after_resident_image_loss()
{
    constexpr uint32_t width = 64, height = 48;
    GraphicsDelayedDevice device;
    device.install(G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE);
    device.complete = true;
    queue_worker = false;
    pump_on_sleep = true;
    const G2DSurfaceDesc desc{20, 12, 20 * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    G2DSurface *surface = nullptr;
    assert(g2d_surface_create_device_target(&desc, &surface) == G2D_OK);
    const G2DCommand fill{sizeof(G2DCommand), G2D_OP_FILL, 0, surface, nullptr,
                          {0, 0, 20, 12}, 0, 0, {171, 31, 92, 255}, 0};
    G2DFence *fence = nullptr;
    assert(g2d_submit_device_frame(&fill, 1, nullptr, 0, &fence) == G2D_OK);
    assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS) == G2D_OK && !device.downloads);
    g2d_fence_release(fence);

    auto *image = new GfxRetainedImage{surface, 1};
    ++live_capture_images;
    SHEET *bottom = make_sheet(width, height, 16), *window = make_sheet(28, 20, 199);
    window->bx = 10;
    window->by = 7;
    window->front = bottom;
    bottom->next = window;
    GfxRetainedImage *retired = nullptr;
    lock_sheet_manager();
    assert(window_gpu_publish_paint_locked(window, {image, {0, 0, 20, 12}, 4, 3, true, true}, &retired));
    unlock_sheet_manager();
    assert(!retired);
    gfx_retained_image_release(image);

    framebuffer.assign(width * height, {16, 16, 16, 255});
    for (unsigned y = 7; y < 27; ++y)
        for (unsigned x = 10; x < 38; ++x)
            framebuffer[y * width + x] = x >= 14 && x < 34 && y >= 10 && y < 22
                ? SHEET_BUFFER{171, 31, 92, 255} : SHEET_BUFFER{199, 199, 199, 255};
    std::vector<SHEET_BUFFER> composition(width * height);
    FrameBufferConfig config{framebuffer.data(), width, PixelFormat::kRGBR};
    SHEET_INFO manager{bottom, composition.data(), width, height, {}, &config, 2};
    sht_img = &manager;
    presented.clear();
    device.remove();
    g_sheet_cpu_resync_needed = false;
    const unsigned before = rearmed_windows;
    // The first damage is only one pixel. All of the retired image must
    // nevertheless be redrawn, including the previously visible scanout.
    refresh_part_sheet(&manager, 16, 12, 17, 13);
    for (unsigned turn = 0; turn < 16 && (g_sheet_damage_queue.pending || g_sheet_frame.active); ++turn)
        flush_sheet_damage_queue_now(&manager);
    assert(!g_sheet_damage_queue.pending && sheet_frame_diagnostic_state_clear() && !presented.empty());
    assert(rearmed_windows == before + 1 && !live_capture_images);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x)
        {
            const bool in_window = x >= 10 && x < 38 && y >= 7 && y < 27;
            const bool in_old_image = x >= 14 && x < 34 && y >= 10 && y < 22;
            const unsigned shade = in_window && !in_old_image ? 199 : 16;
            const auto &pixel = framebuffer[y * width + x];
            assert(pixel.r == shade && pixel.g == shade && pixel.b == shade);
        }
    sht_img = nullptr;
    pump_on_sleep = false;
    queue_worker = true;
    delete_sheet(&manager, window);
    delete_sheet(&manager, bottom);
    puts("PASS CPU compositor retires a lost native layer and refreshes its entire former scanout");
}

int main()
{
    manager_lock = &g_sheet_manager_lock;
    generation = &g_sheet_generation;
    constexpr uint32_t width = 1280, height = 768;
    framebuffer.assign(width * height, {0xdd, 0xdd, 0xdd, 0xdd});
    std::vector<SHEET_BUFFER> source(width * height, {16, 32, 48, 255});
    std::vector<SHEET_BUFFER> composition(width * height);
    FrameBufferConfig config = {framebuffer.data(), width, PixelFormat::kRGBR};
    SHEET sheet = {nullptr, source.data(), width, height, FixedSheetType, 0, 0, nullptr, 0};
    SHEET_INFO manager = {&sheet, composition.data(), width, height, {}, &config, 0};

    // Translate and clip the whole Paint request before entering the queue.
    const G2DRect moves[] = {{11, 14, 16, 16}, {1259, 750, 16, 16}, {0, 0, 2, 2}};
    refresh_sheet_regions(&manager, moves, 3, -3, -6);
    assert(g_sheet_damage_queue.count == 2 && g_sheet_damage_queue.timing.requests == 1);
    flush_sheet_damage_queue_now(&manager);
    assert(presented.size() == 2 && g_sheet_damage_stats.flushed_pixels == 512);
    assert(framebuffer[8 * width + 8].r == 16);
    assert(framebuffer[744 * width + 1256].g == 32);
    assert(framebuffer[400 * width + 500].r == 0xdd);
    unsigned warm_allocations = allocations;
    assert(warm_allocations == 2);
    refresh_part_sheet(&manager, 8, 8, 24, 24);
    flush_sheet_damage_queue_now(&manager);
    assert(allocations == warm_allocations && presented.size() == 3);

    // Intersecting thin rectangles must not expand into a large bounding box.
    SheetDamageRect vertical = {100, 100, 101, 700}, horizontal = {100, 100, 1100, 101};
    assert(!sheet_damage_should_merge(&vertical, &horizontal));
    SheetDamageRect adjacent = {24, 8, 40, 24};
    SheetDamageRect original = {8, 8, 24, 24};
    assert(sheet_damage_should_merge(&original, &adjacent));

    // A single intervening mutation is retried and publishes the fresh capture.
    source[10 * width + 10] = {77, 88, 99, 255};
    injected_mutations = 1;
    refresh_part_sheet(&manager, 8, 8, 24, 24);
    flush_sheet_damage_queue_now(&manager);
    assert(framebuffer[10 * width + 10].r == 77 && presented.size() == 4);

    // Repeated invalidation preserves both the previous frame and pending damage.
    source[10 * width + 10] = {111, 112, 113, 255};
    injected_mutations = 100;
    refresh_part_sheet(&manager, 8, 8, 24, 24);
    flush_sheet_damage_queue_now(&manager);
    assert(framebuffer[10 * width + 10].r == 77 && presented.size() == 4);
    assert(g_sheet_damage_queue.pending && !SheetIsRefreshing);
    injected_mutations = 0;
    flush_sheet_damage_queue_now(&manager);
    assert(framebuffer[10 * width + 10].r == 111 && presented.size() == 5);
    assert(!g_sheet_damage_queue.pending && allocations == warm_allocations);

    // Allocation failure must retain pending damage and recover on the next frame.
    fail_allocation = true;
    refresh_part_sheet(&manager, 100, 100, 228, 228);
    flush_sheet_damage_queue_now(&manager);
    assert(presented.size() == 5 && g_sheet_damage_queue.pending);
    assert(framebuffer[100 * width + 100].r == 0xdd);
    fail_allocation = false;
    flush_sheet_damage_queue_now(&manager);
    assert(presented.size() == 6 && !g_sheet_damage_queue.pending);
    assert(framebuffer[100 * width + 100].r == 16);
    assert(spin_depth == 0 && !SheetIsRefreshing && !SheetIsCreating);
    // A writer requests a new frame after every manager-lock chunk. The
    // production capture's preemptible lifetime gate delays those commits,
    // lets this frame finish, then permits the fresh pixels on the next frame.
    unsigned writer_attempts = 0, committed_writes = 0;
    std::function<void()> writer_attempt;
    writer_attempt = [&] {
        ++writer_attempts;
        assert(lifetime_depth != 0 && !spin_depth && irq_enabled);
        deferred_window_writer = [&] {
            assert(!lifetime_depth && !spin_depth && irq_enabled);
            lock_sheet_manager();
            for (auto &pixel : source) pixel = {222, 223, 224, 255};
            sheet_manager_note_mutation();
            unlock_sheet_manager();
            ++committed_writes;
        };
        after_copy_unlock = writer_attempt;
    };
    after_copy_unlock = writer_attempt;
    refresh_sheet(&manager);
    flush_sheet_damage_queue_now(&manager);
    after_copy_unlock = {};
    assert(writer_attempts > 2 && committed_writes == 1 && !deferred_window_writer);
    assert(presented.size() == 7 && !g_sheet_damage_queue.pending);
    assert(framebuffer[400 * width + 500].r == 16 && source[400 * width + 500].r == 222);
    assert(framebuffer[10 * width + 10].r == 111);
    refresh_sheet(&manager);
    flush_sheet_damage_queue_now(&manager);
    assert(presented.size() == 8 && framebuffer[400 * width + 500].r == 222);
    assert(framebuffer[10 * width + 10].r == 222 && !g_sheet_damage_queue.pending);
    assert(!lifetime_depth && irq_enabled);

    test_independent_cursor_snapshot();
    test_chunked_snapshot_and_reclamation();
    test_legacy_composition_pixels();
    test_cpu_rectangles_return_to_input_before_publication();
    test_peek_rectangles_and_pending_batches();
    test_small_peek_view_on_full_hd_screen();
    test_cpu_and_gpu_composition_transitions();
    test_gpu_direct_present_and_cpu_resync(G2D_RGBA8888);
    test_gpu_direct_present_and_cpu_resync(G2D_BGRA8888);
    test_gpu_retained_partial_damage();
    test_full_gpu_repaint_while_present_is_busy();
    test_opaque_cover_and_pending_spans();
    test_pending_gpu_frame_retains_capture_and_publication();
    test_retained_gpu_window_layer();
    test_opaque_gpu_snapshot();
    test_framed_gpu_snapshot_volume();
    test_native_alpha_gpu_window_layer();
    test_cpu_frame_after_resident_image_loss();
    test_accelerated_frame_cadence();
    std::free(g_compose_entries);
    std::free(g_compose_pixels);
    std::puts("distant_damage=512_pixels storage_reuse=passed stale_capture=passed allocation_retry=passed bounded_64KiB_capture=passed detach_reclamation=passed continuous_writer_progress=passed");
}
