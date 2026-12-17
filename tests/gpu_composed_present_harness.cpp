// The adapter has separate GPU storage; queue, Surface and worker are production code.
#include "../kmod/gpu/cursor_handoff.h"
#include "../kmod/gpu/display_patch.h"
#include "../kmod/gpu/nvidia/boot.h"
#include "../kmod/gpu/nvidia/probe.h"
#include <fbdev.h>
#include <graphics/accel2d_damage.h>
#include <graphics/accel2d_device_frame.h>
#include <graphics/gpu_platform.h>
#include <graphics/gpu_runtime.h>
#include <graphics/perf.h>
#include <serial_overlay.h>
#include <string>
#define main existing_queue_main
#include "accel2d_queue_harness.cpp"
#undef main

enum class Output
{
    None,
    Accelerated,
    Recovering,
    VirtioCpu,
    VirtioRestarting,
    VmwareCpu,
    VmwareRestarting,
    FirmwareCpu,
    FirmwareRender,
    Lost
};

#include "nvidia_stage.inc"

enum class ScenePatchRetry
{
    None,
    Render,
    Present
};

static unsigned cpu_uploads, cpu_presents;
static bool     cpu_recovery_enabled;

struct CpuOutput
{
    G2DStatus upload(void *, const G2DSurfaceView &, const gpu::DisplayPatch *panel)
    {
        assert(cpu_recovery_enabled);
        assert(panel && panel->source.pixels);
        ++cpu_uploads;
        return G2D_OK;
    }
    G2DStatus present(void *)
    {
        assert(cpu_recovery_enabled);
        ++cpu_presents;
        return G2D_OK;
    }
    G2DStatus present_cpu(const G2DSurfaceView &, const G2DRect *, const gpu::DisplayPatch *)
    {
        assert(false);
        return G2D_INVALID;
    }
};

struct TestDisplayState
{
    const FrameBufferConfig *firmware{};
    FrameBufferConfig        mirror{};
    GpuPciDevice pci = [] {
        GpuPciDevice device{};
        device.vendor = 0x1af4;
        device.device = 0x1050;
        return device;
    }();
    struct
    {
        bool firmware_binding_ready{};
        struct
        {
            bool current(const GpuPciDevice &, const G2DRect *) const { assert(false); return false; }
        } firmware_binding;
    } gen95;
    CpuOutput virtio_cpu, vmware_cpu;
    struct
    {
        uint64_t pixels{};
        uint64_t partial_scanout_pixels() const { return pixels; }
    } virgl;
    struct
    {
        bool take_trace(gpu::IntelBatchTime &)
        {
            return false;
        }
        uint64_t dropped_traces()
        {
            return 0;
        }
    } skylake;
    void                   *cpu_scanout{};
    G2DSurface             *surface{}, *composed_surface{}, *overlay_surface{}, *overlay_output{};
    G2DSurface             *composed_patch_surfaces[G2D_DISPLAY_MAX_REGIONS]{};
    G2DFence               *pending{}, *overlay_pending{}, *pending_overlay_merge{};
    G2DDamage               composed_damage{};
    GraphicsPerfStamp       pending_performance{};
    struct
    {
        uint64_t started_ns{}, submitted_ns{}, completed_ns{}, generation{};
        bool active{}, presented{};
    } direct_frame;
    GraphicsGpuPresentStats present_stats{};
    Output                  output{Output::Accelerated};
    uint64_t                framebuffer_generation{}, overlay_generation{}, last_attempt{}, frames{};
    uint64_t composed_damage_generation{}, overlay_framebuffer_generation{}, overlay_present_generation{};
    uint64_t retry_after{};
    uint32_t restart_attempts{};
    bool     selected{true}, announced{}, restored_frame_pending{}, cpu_visible{}, accelerated_copy_valid{};
    bool     composed_announced{};
    NvidiaStage nvidia_stage{};
    uint64_t nvidia_registration_started{};
    bool     nvidia_has_scanout{};
    bool     vega_display_pending{}, vega_restart_pending{}, registered{}, renderer_stopped{};
    uint64_t vega_registration_started{};
    void    *renderer{};
    bool     composed_resync_requested{}, overlay_output_pending{};
    bool     composed_present_waiting{}, retain_overlay_merge{};
    bool     composed_update_active{}, composed_full_active{};
    uint64_t composed_full_generation{};
    bool     overlay_output_valid{};
    bool     overlay_partial_announced{};
    struct
    {
        G2DCommand commands[G2D_DISPLAY_MAX_REGIONS]{};
        uint64_t   previous_generation{};
        uint32_t   count{};
        ScenePatchRetry phase{};
    } scene_patch_retry;
    struct
    {
        G2DFence *merge{}, *present{};
        uint64_t  framebuffer_generation{}, overlay_generation{};
        uint64_t  submitted_ns{}, partial_pixels_before{};
        GraphicsPerfStamp performance{};
        bool      ready{}, queued_with_panel{};
    } direct_output;
    bool     cpu_rebuild_pending{};
    uint64_t cpu_rebuild_generation{};
};

static TestDisplayState        state;
static bool                    nvidia_paint_enabled;
static bool                    live_paint_enabled;
static gpu::FrameTimingTracker frame_timing;
static gpu::CursorHandoff      cursor_handoff;
static uint64_t                framebuffer_version{1}, overlay_version{1};
static bool                    display_worker{true}, overlay_visible{true};
static bool                    permission_displayed;
static SerialOverlayRect       overlay_rect{40, 32, 60, 46};
static constexpr uint32_t      overlay_stride = 24 * 4; // Exercise padding independent of the framebuffer pitch.
static uint8_t                 overlay_pixels[overlay_stride * 14];
static unsigned                recoveries;
static std::vector<std::string> timing_lines;
static bool                    damage_pending;
static bool                    damage_exact{true}, damage_complete{};
static bool                    advance_generation_on_read{};
static FbdevDamageRect         published_damage{};
static G2DDamage               published_regions{};
struct SHEET_INFO;
static SHEET_INFO *sht_img{};
static unsigned    resync_requests;
static void        refresh_part_sheet(SHEET_INFO *, int, int, int, int)
{
    ++resync_requests;
}

uint64_t gpu_now_ns()
{
    return clock_ns.load();
}
bool graphics_gpu_is_worker()
{
    return display_worker;
}
void graphics_gpu_initialize(const FrameBufferConfig &)
{
    assert(false);
}
uint64_t fbdev_present_generation()
{
    const uint64_t observed = framebuffer_version;
    if (advance_generation_on_read)
    {
        // A producer finishes another write before the update lock is taken.
        ++framebuffer_version;
        advance_generation_on_read = false;
    }
    return observed;
}
uint64_t serial_overlay_present_generation()
{
    return overlay_version;
}
bool graphics_permissions_active() { return permission_displayed; }
extern "C" bool serial_overlay_present_frame(SerialOverlayFrame *frame)
{
    if (!overlay_visible) return false;
    *frame = {overlay_rect, overlay_pixels, overlay_stride};
    return true;
}
bool fbdev_take_present_damage(FbdevDamageRect *damage)
{
    if (!damage_pending) return false;
    *damage        = published_damage;
    damage_pending = false;
    published_regions = {};
    return true;
}
bool fbdev_take_present_update(FbdevPresentUpdate *update)
{
    if (!damage_pending) return false;
    *update        = {published_damage, framebuffer_version, damage_exact, damage_complete};
    damage_pending = false;
    published_regions = {};
    return true;
}
bool graphics_diagnostics_start()
{
    return true;
}
template <class... Args>
void graphics_diagnostics_printf(const char *format, Args... args)
{
    char line[1024];
    std::snprintf(line, sizeof(line), format, args...);
    if (std::strncmp(line, "FRAME_TIME ", 11) == 0) timing_lines.emplace_back(line);
}
static unsigned restored_frames;

template <class... Args>
void write_serial_fmt(const char *format, Args...)
{
    if (std::strcmp(format, "gpu desktop: acceleration restored frame visible attempt=%u\n") == 0)
        ++restored_frames;
}
static void begin_recovery()
{
    ++recoveries;
    live_paint_enabled = false;
    state.output = cpu_recovery_enabled ? Output::VirtioCpu : Output::Recovering;
    state.cpu_visible = false; // start_cpu_output() invalidates the old owner's visibility.
}
[[maybe_unused]] static void restart_acceleration(uint64_t)
{
    // This fixture has no restart budget. It observes the recovered CPU owner.
    assert(cpu_recovery_enabled);
}
static void schedule_nvidia_restart(uint64_t)
{
    assert(state.output == Output::FirmwareCpu && !state.cpu_visible);
}
static void service_intel_gen95_display(uint64_t) {}

static unsigned mirror_calls, nvidia_install_calls;
static bool nvidia_ready, mirror_ok;
static G2DStatus nvidia_install_status;

namespace gpu::nvidia {
class NvidiaCopyBackend
{
public:
    G2DStatus install()
    {
        assert(state.renderer == this && state.output == Output::FirmwareCpu && !state.registered);
        return G2D_OK;
    }
    BootResult stop() { assert(false); return {"retire", G2D_INVALID}; }
    bool retired() const { assert(false); return false; }
    G2DStatus install_display()
    {
        assert(state.registered && state.output == Output::FirmwareRender && state.renderer == this);
        ++nvidia_install_calls;
        return nvidia_install_status;
    }
    bool native_display() const { return true; }
    G2DStatus firmware_output_status() const { return G2D_OK; }
};

static NvidiaCopyBackend blackwell;

G2DStatus take_renderer(ReadyRenderer &ready)
{
    if (!nvidia_ready) return G2D_PENDING;
    nvidia_ready = false;
    ready.pci.vendor = kVendor;
    ready.pci.device = 0x2d59;
    ready.renderer = &blackwell;
    ready.has_scanout = true;
    return G2D_OK;
}

G2DStatus display_restart_status()
{
    assert(false);
    return G2D_INVALID;
}
} // namespace gpu::nvidia

static G2DStatus vega_startup_status, vega_install_status, vega_restart_result, vega_register_status;
static unsigned vega_install_calls, vega_restart_calls, vega_register_calls, vega_stop_calls;
static bool vega_worker_pending, vega_channels_retired;
static uint32_t perf_renderer_vendor, perf_renderer_device;

void graphics_perf_set_renderer(uint32_t vendor, uint32_t device)
{
    perf_renderer_vendor = vendor;
    perf_renderer_device = device;
}

namespace gpu::amd {
inline constexpr uint16_t kVendor = 0x1002;
struct VegaBackend
{
    G2DStatus binding{G2D_OK};
    G2DStatus firmware_output_status() const { return binding; }
    bool direct_scanout() const { return true; }
    bool device_display_copy() const { return true; }
    bool can_restart() const { assert(!vega_worker_pending); return vega_channels_retired; }
    bool retired() const { assert(!vega_worker_pending); return vega_channels_retired; }
    G2DStatus install()
    {
        assert(!vega_worker_pending && state.output == Output::FirmwareCpu && !state.registered);
        assert(!state.vega_display_pending || (mirror_calls == 1 && mirror_ok));
        ++vega_register_calls;
        return vega_register_status;
    }
    struct StopResult
    {
        const char *stage;
        G2DStatus status;
    };
    StopResult stop()
    {
        assert(!state.registered && !vega_worker_pending);
        ++vega_stop_calls;
        return {"mec-park", G2D_OK};
    }
    G2DStatus install_display()
    {
        assert(state.registered && state.renderer == this && !vega_worker_pending);
        assert(state.output == Output::FirmwareRender || state.output == Output::FirmwareCpu);
        ++vega_install_calls;
        return vega_install_status;
    }
} vega;

static G2DStatus take_vega_renderer(GpuPciDevice &pci, VegaBackend *&renderer)
{
    if (vega_startup_status == G2D_OK)
    {
        pci.vendor = kVendor;
        pci.device = 0x687f;
        renderer = &vega;
    }
    return vega_startup_status;
}

static bool start_vega_restart()
{
    assert(!vega_worker_pending && vega_channels_retired);
    vega_worker_pending = true;
    ++vega_restart_calls;
    return true;
}

static G2DStatus vega_restart_status()
{
    return vega_worker_pending ? G2D_PENDING : vega_restart_result;
}
} // namespace gpu::amd

static bool prepare_display_mirror(const FrameBufferConfig &framebuffer, uint64_t bytes)
{
    assert(&framebuffer == state.firmware && bytes == uint64_t(framebuffer.pixels_per_scan_line) *
                                                   framebuffer.vertical_resolution * 4);
    ++mirror_calls;
    if (mirror_ok) state.mirror = framebuffer;
    return mirror_ok;
}

#include "gpu_composed_production.inc"

bool fbdev_take_present_regions(FbdevPresentRegions *update)
{
    const G2DDamage exact = published_regions;
    FbdevPresentUpdate legacy{};
    if (!fbdev_take_present_update(&legacy)) return false;
    *update = {legacy.generation, exact};
    if (!exact.count && (legacy.exact || legacy.complete))
        update->damage.add({int32_t(legacy.damage.x1), int32_t(legacy.damage.y1),
                            legacy.damage.x2 - legacy.damage.x1, legacy.damage.y2 - legacy.damage.y1});
    return true;
}

namespace {
constexpr uint32_t width = 64, height = 48;
const G2DColor     background{37, 79, 173, 255};
const G2DColor     overlay_color{201, 22, 99, 0};
uint32_t           native_format = G2D_RGBA8888;
uint64_t           native_present_delay_ns;
bool               native_present_busy;
G2DDamage          native_regions;

G2DStatus native_present(void *context, void *object, const G2DSurfaceDesc *desc)
{
    assert(desc && desc->format == native_format);
    if (native_present_busy) return G2D_BUSY; // Rejection accepts no device work.
    clock_ns += native_present_delay_ns;
    return FakeDevice::present(context, object, desc);
}

G2DStatus native_present_damage(void *context, void *object, const G2DSurfaceDesc *desc, const G2DRect *damage)
{
    assert(desc && desc->format == native_format);
    if (native_present_busy) return G2D_BUSY;
    clock_ns += native_present_delay_ns;
    return FakeDevice::present_damage(context, object, desc, damage);
}

G2DStatus native_present_regions(void *context, void *object, const G2DSurfaceDesc *desc, const G2DRect *regions,
                                 uint32_t count)
{
    native_regions = g2d_display_damage(*desc, regions, count);
    const G2DRect bounds = native_regions.bounds();
    return native_present_damage(context, object, desc, &bounds);
}

void check_pixel(const FakeDevice &device, uint32_t x, uint32_t y, G2DColor color)
{
    assert(!device.scanout.empty() && device.scanout.size() % height == 0);
    const size_t stride = device.scanout.size() / height;
    const auto  *p      = device.scanout.data() + y * stride + x * 4;
    const uint8_t red = native_format == G2D_BGRA8888 ? p[2] : p[0];
    const uint8_t blue = native_format == G2D_BGRA8888 ? p[0] : p[2];
    if (red != color.r || p[1] != color.g || blue != color.b)
        std::fprintf(stderr, "pixel %u,%u is %u,%u,%u, expected %u,%u,%u\n", x, y, p[0], p[1], p[2], color.r, color.g,
                     color.b);
    assert(red == color.r && p[1] == color.g && blue == color.b);
}

void paint_panel(G2DColor color)
{
    const bool bgra = native_format == G2D_BGRA8888;
    for (int y = 0; y < overlay_rect.y2 - overlay_rect.y1; ++y)
        for (int x = 0; x < overlay_rect.x2 - overlay_rect.x1; ++x)
        {
            auto *pixel = overlay_pixels + y * overlay_stride + x * 4;
            pixel[0] = bgra ? color.b : color.r;
            pixel[1] = color.g;
            pixel[2] = bgra ? color.r : color.b;
            pixel[3] = color.a;
        }
    ++overlay_version;
}

void service_display()
{
    for (unsigned i = 0; i < 32; ++i)
    {
        clock_ns += 20000000;
        g2d_service();
        graphics_gpu_service();
    }
    assert(!state.pending && !state.overlay_pending);
}

void direct_frame_completion(bool bgra, bool check_cursor)
{
    state = {};
    frame_timing = {};
    cursor_handoff = {};
    timing_lines.clear();
    framebuffer_version = overlay_version = 1;
    overlay_visible = false;
    display_worker = true;
    damage_pending = advance_generation_on_read = false;
    native_format = bgra ? G2D_BGRA8888 : G2D_RGBA8888;
    native_present_delay_ns = 7000000;
    FakeDevice device;
    device.install_native();
    const G2DDisplayOps ops{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), native_present, native_present_damage};
    assert(g2d_register_display(&device, &ops) == G2D_OK);
    device.fail_download = true;
    std::vector<uint8_t> stale_mirror(width * height * 4, 0);
    state.mirror = {stale_mirror.data(), width, width, height, bgra ? PixelFormat::kBGRR : PixelFormat::kRGBR};
    state.firmware = &state.mirror;
    state.surface = surface(native_format, width, height);
    G2DSurface *scene = surface(native_format, width, height);
    const auto command = fill(scene, background);
    G2DFence *fence = nullptr;
    assert(g2d_submit_device_frame(&command, 1, nullptr, 0, &fence) == G2D_OK);
    pump(fence);
    g2d_fence_release(fence);

    auto start = [&] {
        gpu::FrameTime frame{};
        frame.request.add(clock_ns.load() - 1000, true);
        frame.started_ns = clock_ns.load();
        frame.width = width;
        frame.height = height;
        frame.full = true;
        graphics_gpu_frame_started(frame.started_ns);
        return frame;
    };
    auto ready = [&](gpu::FrameTime frame) {
        clock_ns += 1000000; // Sheet bookkeeping follows the synchronous presentation.
        frame.ready_ns = clock_ns.load();
        graphics_gpu_frame_ready(frame);
    };
    auto separate = [&] {
        cursor_handoff = {};
        cursor_handoff.allow(true);
        cursor_handoff.separate(true);
    };

    clock_ns += 1000000000;
    separate();
    auto frame = start();
    const uint64_t submitted = clock_ns.load();
    assert(graphics_gpu_present_composed(scene) == G2D_OK);
    const uint64_t completed = clock_ns.load();
    const unsigned presents = device.presents;
    assert(!cursor_handoff.visible());
    ready(frame);
    assert(device.presents == presents); // No overlay or extra submission may repair the handoff.
    check_pixel(device, 4, 4, background);
    if (check_cursor)
    {
        assert(cursor_handoff.visible());
        // The CPU framebuffer generation need not change for a GPU-only frame.
        // Never reuse the previous successful presentation for this new frame.
        separate();
        frame = start();
        ready(frame);
        assert(!cursor_handoff.visible());

        separate();
        frame = start();
        assert(graphics_gpu_present_composed(scene) == G2D_OK);
        cursor_handoff.separate(false);
        cursor_handoff.separate(true); // Completion belongs to the older separation epoch.
        ready(frame);
        assert(!cursor_handoff.visible());

        separate();
        frame = start();
        native_present_busy = true;
        assert(graphics_gpu_present_composed(scene) == G2D_BUSY);
        native_present_busy = false;
        ready(frame);
        assert(!cursor_handoff.visible());

        separate();
        frame = start();
        assert(graphics_gpu_present_composed(scene) == G2D_OK);
        frame.failed = true; // A failed frame-wide publication is not cursor-clear proof.
        ready(frame);
        assert(!cursor_handoff.visible());

        separate();
        frame = start();
        assert(graphics_gpu_present_composed(scene) == G2D_OK);
        ++frame.started_ns; // Even a mismatched callback cannot consume this acknowledgement.
        ready(frame);
        assert(!cursor_handoff.visible());
    }
    else
    {
        gpu::FrameTime sample{};
        assert(frame_timing.pop(sample));
        assert(sample.full && sample.gpu_completion && !sample.failed && sample.status == G2D_OK);
        assert(sample.started_ns == frame.started_ns && sample.ready_ns == submitted);
        assert(sample.submitted_ns == submitted && sample.completed_ns == completed);
        assert(sample.request.requests == 1 && sample.coalesced == 0);
        gpu::FrameTime extra{};
        assert(!frame_timing.pop(extra));
        assert(!frame_timing.idle(completed + 500000000 - 1, 500000000));
        assert(frame_timing.idle(completed + 500000000, 500000000));
        frame_timing.record(sample);
        clock_ns = completed + 500000000 - 1;
        graphics_gpu_service();
        assert(timing_lines.empty() && device.presents == presents);
        clock_ns = completed + 600000000;
        graphics_gpu_service();
        assert(timing_lines.size() == 1 && device.presents == presents);
        assert(timing_lines[0].find("endpoint=gpu-present-complete") != std::string::npos);
    }
    assert(framebuffer_version == 1 && device.downloads == 0);
    g2d_surface_release(scene);
    g2d_surface_release(state.composed_surface);
    g2d_surface_release(state.surface);
    state = {};
    device.remove();
    assert(live_allocations == 0);
    native_present_delay_ns = 0;
    std::printf("direct-frame case=%s format=%u extra_presents=0 downloads=0 PASS\n",
                check_cursor ? "cursor" : "timing", native_format);
}

void optional_panel_memory_pressure(bool with_direct_failure)
{
    state = {};
    state.pci.vendor = gpu::nvidia::kVendor;
    native_format = G2D_RGBA8888;
    overlay_visible = with_direct_failure;
    paint_panel(overlay_color);

    FakeDevice device;
    device.install_native();
    device.fail_download = true;
    const G2DDisplayOps ops{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), native_present, native_present_damage};
    assert(g2d_register_display(&device, &ops) == G2D_OK);

    std::vector<uint8_t> mirror(width * height * 4);
    state.mirror = {mirror.data(), width, width, height, PixelFormat::kRGBR};
    state.surface = surface(native_format, width, height);
    G2DSurface *scene = surface(native_format, width, height);
    const auto command = fill(scene, background);
    G2DFence *fence{};
    assert(g2d_submit_device_frame(&command, 1, nullptr, 0, &fence) == G2D_OK);
    pump(fence);
    g2d_fence_release(fence);

    device.fail_create = true;
    if (with_direct_failure)
    {
        assert(graphics_gpu_present_composed(scene, &command.rect) == G2D_PENDING);
        pump(state.direct_output.merge, G2D_NO_MEMORY);
    }
    assert(graphics_gpu_present_composed(scene, &command.rect) == G2D_OK);
    assert(device.presents == 1 && state.composed_surface == scene && !state.overlay_output_valid);
    check_pixel(device, 4, 4, background);
    check_pixel(device, 45, 35, background);

    overlay_visible = true;
    clock_ns += 20000000;
    graphics_gpu_service();
    assert(state.pending && !state.overlay_pending);
    pump(state.pending, G2D_DEPENDENCY_FAILED);
    graphics_gpu_service();
    assert(!state.pending && state.output == Output::Accelerated);
    assert(g2d_driver_capabilities() && state.composed_surface == scene && !state.overlay_output_valid);
    assert(device.presents == 1 && !recoveries && !device.downloads);
    check_pixel(device, 45, 35, background);

    device.fail_create = false;
    service_display();
    assert(device.presents == 2 && state.overlay_output_valid && !device.downloads);
    check_pixel(device, 4, 4, background);
    check_pixel(device, 45, 35, overlay_color);

    // A merge that contains a real desktop update cannot be left out.
    device.fail_create = true;
    published_damage = {3, 3, 7, 7};
    damage_pending   = true;
    ++framebuffer_version;
    clock_ns += 20000000;
    graphics_gpu_service();
    assert(state.pending);
    pump(state.pending, G2D_DEPENDENCY_FAILED);
    graphics_gpu_service();
    assert(!state.pending && state.output == Output::Recovering);
    assert(device.presents == 2 && state.present_stats.present_failures == 1);

    graphics_gpu_invalidate_composed_scene();
    g2d_surface_release(scene);
    g2d_surface_release(state.overlay_surface);
    g2d_surface_release(state.overlay_output);
    g2d_surface_release(state.surface);
    device.remove();
    assert(live_allocations == 0);
}

struct LimitedDisplayDevice : FakeDevice
{
    bool fail_full_size{};
    unsigned max_surfaces{unsigned(-1)}, rejected_allocations{};

    static G2DStatus create(void *context, const G2DSurfaceDesc *desc, void **object)
    {
        auto &self = static_cast<LimitedDisplayDevice &>(get(context));
        if ((self.fail_full_size && desc->width == width && desc->height == height) ||
            self.live >= self.max_surfaces)
        {
            *object = nullptr;
            ++self.rejected_allocations;
            return G2D_NO_MEMORY;
        }
        return FakeDevice::create(context, desc, object);
    }

    void install()
    {
        auto single = ops();
        single.create_surface = create;
        const G2DDriverDesc desc{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverDesc), "limited-display",
                                 G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE};
        const G2DDriverOps3 driver{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverOps3), single, enqueue_batch,
                                   upload_region, upload_regions};
        const G2DDisplayRegionOps2 display{
            {{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayRegionOps2), native_present, native_present_damage},
             native_present_regions}, G2D_DISPLAY_BUSY_PRESERVES_SCANOUT};
        auto *context = static_cast<FakeDevice *>(this);
        assert(g2d_register_driver3(&desc, &driver, context) == G2D_OK);
        assert(g2d_register_display(context, &display.region.display) == G2D_OK);
    }
};

void panel_memory_pressure_with_desktop_patches(uint16_t vendor, uint32_t format, bool warm_panel = false)
{
    state = {};
    state.pci.vendor = vendor;
    native_format = format;
    live_paint_enabled = true;
    overlay_visible = permission_displayed = damage_pending = native_present_busy = false;
    recoveries = resync_requests = 0;
    framebuffer_version = overlay_version = 1;
    LimitedDisplayDevice device;
    device.fail_download = true;
    device.install();
    std::vector<uint8_t> mirror(width * height * 4);
    state.mirror = {mirror.data(), width, width, height,
                    format == G2D_BGRA8888 ? PixelFormat::kBGRR : PixelFormat::kRGBR};
    state.surface = surface(format, width, height);
    G2DSurface *scene = surface(format, width, height);
    const auto full = fill(scene, background);
    G2DFence *render = nullptr;
    assert(g2d_submit_device_frame(&full, 1, nullptr, 0, &render) == G2D_OK);
    pump(render);
    g2d_fence_release(render);
    if (warm_panel)
    {
        overlay_visible = true;
        paint_panel(overlay_color);
        assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_PENDING);
        pump(state.direct_output.merge);
    }
    assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_OK);
    const unsigned initial_batches = device.native_submits;

    const auto publish = [](const G2DRect &rect, G2DColor color) {
        auto view = mirror_view();
        view.access = G2D_ACCESS_WRITE;
        assert(g2d_fill_rect(&view, &rect, color) == G2D_OK);
        assert(published_regions.add_exact(rect));
        damage_pending = true;
        ++framebuffer_version;
    };
    const G2DRect first{2, 3, 3, 4}, second{26, 30, 2, 2};
    const G2DColor captured{159, 42, 21, 255}, updated{51, 192, 59, 255}, extra{64, 19, 209, 255};
    publish(first, captured);
    const uint64_t captured_generation = framebuffer_version;
    paint_panel(overlay_color);
    overlay_visible = true;
    if (warm_panel)
        device.max_surfaces = device.live; // Capacity includes the previous decorated output.
    else
        device.fail_full_size = true;
    clock_ns += 20000000;
    graphics_gpu_service();
    assert(state.pending && !damage_pending);
    pump(state.pending, G2D_DEPENDENCY_FAILED);
    assert(device.rejected_allocations && device.presents == 1 && device.native_submits == initial_batches);

    publish(first, updated);
    publish(second, extra);
    graphics_gpu_service();
    assert(state.output == Output::Accelerated && state.composed_surface == scene);
    assert(!state.overlay_output);
    assert(state.framebuffer_generation < captured_generation && !graphics_gpu_can_present_composed());
    assert(graphics_gpu_composed_scene_state() == GraphicsGpuComposedSceneState::Busy);
    assert(graphics_gpu_begin_full_composition()); // Independent rendering can continue while scanout waits.
    fail_after = 0;
    graphics_gpu_service(); // Transient queue allocation failure keeps the same staged inputs.
    fail_after = -1;
    assert(device.presents == 1 && !graphics_gpu_can_present_composed());
    graphics_gpu_service();
    assert(state.pending && damage_pending);
    if (vendor == 0x1002)
    {
        native_present_busy = true;
        const unsigned rejected = device.rejected_allocations;
        pump(state.pending, G2D_BUSY);
        graphics_gpu_service();
        assert(device.presents == 1 && device.native_submits == initial_batches + 1 &&
               !graphics_gpu_can_present_composed());
        check_pixel(device, first.x, first.y, background);
        native_present_busy = false;
        graphics_gpu_service();
        assert(state.pending && device.rejected_allocations == rejected);
    }
    pump(state.pending);
    assert(device.presents == 2 && device.native_submits == initial_batches + 1);
    assert(state.framebuffer_generation == captured_generation);
    check_pixel(device, first.x, first.y, captured);
    check_pixel(device, second.x, second.y, background);
    check_pixel(device, overlay_rect.x1, overlay_rect.y1, background);
    const auto expected = warm_panel ? full.rect : first;
    assert(native_regions.count == 1 && native_regions.regions[0].x == expected.x &&
           native_regions.regions[0].y == expected.y && native_regions.regions[0].width == expected.width &&
           native_regions.regions[0].height == expected.height);

    graphics_gpu_end_full_composition();
    device.fail_full_size = false;
    device.max_surfaces = unsigned(-1);
    service_display();
    assert(state.framebuffer_generation == framebuffer_version && !damage_pending && state.overlay_output_valid);
    assert(device.presents == 3 && !device.downloads && !device.quiesces && !recoveries && !resync_requests);
    check_pixel(device, first.x, first.y, updated);
    check_pixel(device, second.x, second.y, extra);
    check_pixel(device, overlay_rect.x1, overlay_rect.y1, overlay_color);
    check_pixel(device, 20, 20, background);
    graphics_gpu_invalidate_composed_scene();
    g2d_surface_release(scene);
    g2d_surface_release(state.surface);
    g2d_surface_release(state.overlay_surface);
    g2d_surface_release(state.overlay_output);
    device.remove();
    assert(!live_allocations);
    std::printf("PASS native panel allocation failure vendor=%04x warm_panel=%u busy_scanout=%u: exact desktop patch "
                "replay, late pixels retained, no CPU recovery or readback\n",
                unsigned(vendor), unsigned(warm_panel), unsigned(vendor == 0x1002));
}

void overlay_after_gpu_only_frame(bool bgra)
{
    state               = {};
    state.pci.vendor    = 0x15ad;
    framebuffer_version = overlay_version = 1;
    overlay_visible = false;
    display_worker  = true;
    damage_pending                   = false;
    recoveries = resync_requests = 0;
    cpu_uploads = cpu_presents = 0;
    cpu_recovery_enabled = false;
    advance_generation_on_read = false;
    native_format = bgra ? G2D_BGRA8888 : G2D_RGBA8888;
    FakeDevice device;
    device.install_native();
    const G2DDisplayOps ops{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), native_present, native_present_damage};
    assert(g2d_register_display(&device, &ops) == G2D_OK);
    device.fail_download = true;
    std::vector<uint8_t> stale_mirror(width * height * 4, 0);
    state.mirror        = {stale_mirror.data(), width, width, height, bgra ? PixelFormat::kBGRR : PixelFormat::kRGBR};
    state.firmware      = &state.mirror;
    state.surface       = surface(native_format, width, height);
    G2DSurface *scene   = surface(native_format, width, height);
    assert(graphics_gpu_composed_format() == native_format);
    const auto  command = fill(scene, background);
    G2DFence   *fence   = nullptr;
    assert(g2d_submit_device_frame(&command, 1, nullptr, 0, &fence) == G2D_OK);
    pump(fence);
    g2d_fence_release(fence);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(scene, G2D_ACCESS_READ, &map) == G2D_BUSY);
    assert(graphics_gpu_present_composed(scene) == G2D_OK);
    g2d_surface_release(scene); // Exactly the ownership handoff used by sheet.cpp.
    check_pixel(device, 4, 4, background);
    auto present_scene = [](G2DSurface *target) {
        const G2DStatus status = graphics_gpu_present_composed(target);
        if (status == G2D_PENDING)
        {
            service_display();
            assert(graphics_gpu_present_composed(target) == G2D_OK);
        }
        else assert(status == G2D_OK);
    };

    auto paint = [&](SerialOverlayRect rect, G2DColor color) {
        for (int y = rect.y1; y < rect.y2; ++y)
            for (int x = rect.x1; x < rect.x2; ++x)
            {
                auto *pixel = stale_mirror.data() + (y * width + x) * 4;
                pixel[0]    = bgra ? color.b : color.r;
                pixel[1]    = color.g;
                pixel[2]    = bgra ? color.r : color.b;
                pixel[3]    = color.a;
            }
    };
    auto publish = [&](SerialOverlayRect rect) {
        published_damage = {uint32_t(rect.x1), uint32_t(rect.y1), uint32_t(rect.x2), uint32_t(rect.y2)};
        damage_pending   = true;
        damage_exact     = true;
        damage_complete  = rect.x1 == 0 && rect.y1 == 0 && rect.x2 == int(width) && rect.y2 == int(height);
        ++framebuffer_version;
    };
    // Only the overlay changes. Every other CPU pixel is deliberately stale.
    paint_panel(overlay_color);
    // A completed scene awaiting admission has priority after accepted work
    // drains. The overlay must not continually refill the display queue.
    native_present_busy = true;
    assert(graphics_gpu_present_composed(state.composed_surface) == G2D_BUSY);
    native_present_busy = false;
    overlay_visible = true;
    const auto waiting_presents = device.presents;
    service_display();
    assert(device.presents == waiting_presents);
    present_scene(state.composed_surface);
    service_display();
    check_pixel(device, 4, 4, background);
    check_pixel(device, 45, 35, overlay_color);
    assert(device.downloads == 0 && !state.overlay_output->cpu_valid);
    assert(state.composed_surface && state.composed_surface->references > 0);
    assert(graphics_gpu_composed_scene_state() == GraphicsGpuComposedSceneState::Ready);

    // Hiding reveals the retained GPU scene without copying stale backing
    // pages into either the CPU mirror or that GPU scene.
    overlay_visible           = false;
    const auto before_restore = framebuffer_version;
    assert(graphics_gpu_restore_composed_scene());
    service_display();
    assert(framebuffer_version == before_restore);
    check_pixel(device, 4, 4, background);
    check_pixel(device, 45, 35, background);

    // A bounded CPU publication must update the retained GPU scene without
    // copying stale mirror pixels outside its exact damage rectangle.
    const G2DColor patch_color{223, 31, 87, 255};
    paint(overlay_rect, patch_color);
    publish(overlay_rect);
    const unsigned batches_before_partial = device.native_submits;
    const unsigned presents_before_partial = device.presents;
    service_display();
    check_pixel(device, 4, 4, background);
    check_pixel(device, 45, 35, patch_color);
    check_pixel(device, 61, 35, background);
    assert(state.composed_surface && !state.composed_surface->cpu_valid);
    assert(device.native_submits == batches_before_partial + 1);
    assert(device.presents == presents_before_partial + 1);
    assert(!state.composed_damage.count);

    // A rejected allocation leaves the new overlay generation unconsumed.
    overlay_visible = true;
    paint_panel(overlay_color);
    const auto generation  = state.overlay_generation;
    fail_after             = 0;
    clock_ns              += 20000000;
    graphics_gpu_service();
    fail_after = -1;
    assert(state.overlay_generation == generation && !state.pending && !state.overlay_pending);
    service_display();
    check_pixel(device, 4, 4, background);
    check_pixel(device, 45, 35, overlay_color);

    // Input arriving while the first overlay is queued is a later version;
    // the accepted upload lease remains pinned until its dependency retires.
    paint_panel({51, 52, 53, 0});
    clock_ns += 20000000;
    graphics_gpu_service();
    assert(state.pending && !graphics_gpu_can_present_composed());
    assert(graphics_gpu_composed_scene_state() == GraphicsGpuComposedSceneState::Busy);
    assert(g2d_cpu_begin(state.overlay_surface, G2D_ACCESS_WRITE, &map) == G2D_BUSY);
    paint_panel({61, 62, 63, 0});
    service_display();
    assert(graphics_gpu_composed_scene_state() == GraphicsGpuComposedSceneState::Ready);
    check_pixel(device, 45, 35, {61, 62, 63, 0});
    check_pixel(device, 4, 4, background);

    // The merge may be accepted even when allocating its presentation fails.
    // Keep that exact merge and its upload lease until admission can retry.
    paint_panel({71, 72, 73, 0});
    const auto previous_overlay  = state.overlay_generation;
    fail_after                   = 4; // Device-frame metadata succeeds; presentation allocation fails.
    clock_ns                    += 20000000;
    graphics_gpu_service();
    fail_after = -1;
    assert(state.overlay_pending && !state.pending && state.overlay_generation == previous_overlay);
    assert(g2d_cpu_begin(state.overlay_surface, G2D_ACCESS_WRITE, &map) == G2D_BUSY);
    service_display();
    check_pixel(device, 4, 4, background);
    check_pixel(device, 45, 35, {71, 72, 73, 0});

    // Two disjoint corner writes can have a full-screen bounding union without
    // publishing a complete CPU image. Its stale interior must not replace GPU pixels.
    sht_img = reinterpret_cast<SHEET_INFO *>(uintptr_t(1));
    paint({0, 0, 2, 2}, {111, 0, 0, 255});
    paint({int(width) - 2, int(height) - 2, int(width), int(height)}, {0, 111, 0, 255});
    publish({0, 0, int(width), int(height)});
    damage_exact = damage_complete = false;
    const auto presents            = device.presents;
    service_display();
    assert(resync_requests == 1 && device.presents == presents && state.composed_surface);
    check_pixel(device, 4, 4, background);
    // Missing damage history must not repeatedly queue the same rebuild.
    ++framebuffer_version;
    service_display();
    assert(resync_requests == 1 && device.presents == presents && state.composed_surface);
    sht_img = nullptr;

    // A verified complete CPU frame can return to the existing fast path.
    paint({0, 0, int(width), int(height)}, {91, 92, 93, 255});
    publish({0, 0, int(width), int(height)});
    service_display();
    assert(!state.composed_surface && !state.composed_resync_requested);
    assert(graphics_gpu_composed_scene_state() == GraphicsGpuComposedSceneState::Unavailable);
    check_pixel(device, 4, 4, {91, 92, 93, 255});
    check_pixel(device, 45, 35, {71, 72, 73, 0});
    overlay_visible = false;
    service_display();
    check_pixel(device, 45, 35, {91, 92, 93, 255});

    // Replacing that CPU frame with another GPU-owned scene retains the new
    // canvas even after its producer drops the transferred reference.
    scene                  = surface(native_format, width, height);
    const auto replacement = fill(scene, background);
    assert(g2d_submit_device_frame(&replacement, 1, nullptr, 0, &fence) == G2D_OK);
    pump(fence);
    g2d_fence_release(fence);
    overlay_visible = true;
    paint_panel(overlay_color);
    present_scene(scene);
    g2d_surface_release(scene);
    // The replacement scene does not contain the already painted debug
    // overlay. It must be reapplied even without another log generation.
    service_display();
    check_pixel(device, 4, 4, background);
    check_pixel(device, 45, 35, overlay_color);
    assert(device.downloads == 0);

    // Loss must drain the accepted display fence before dropping authority.
    // The RAM mirror is deliberately older than the GPU scene. A CPU owner
    // must wait for a complete new publication, not expose that old backing.
    cpu_recovery_enabled = true;
    sht_img = reinterpret_cast<SHEET_INFO *>(uintptr_t(1));
    const unsigned previous_resyncs = resync_requests;
    device.present_result = G2D_DEVICE_LOST;
    ++overlay_version;
    for (unsigned i = 0; i < 32 && !recoveries; ++i)
    {
        clock_ns += 20000000;
        g2d_service();
        graphics_gpu_service();
    }
    assert(recoveries && !state.composed_surface && !state.pending && !state.overlay_pending);
    service_display();
    assert(cpu_uploads == 0 && cpu_presents == 0);
    assert(resync_requests == previous_resyncs + 1 && state.cpu_rebuild_pending);
    assert(!state.cpu_visible);

    // A fresh small write or a bounding union spanning the full screen is
    // still not proof that every CPU pixel has been rebuilt.
    publish({1, 1, 2, 2});
    service_display();
    assert(cpu_uploads == 0 && state.cpu_rebuild_pending);
    publish({0, 0, int(width), int(height)});
    damage_complete = damage_exact = false;
    service_display();
    assert(cpu_uploads == 0 && state.cpu_rebuild_pending);

    // Only the acknowledged complete CPU scene may become visible. Subsequent
    // unchanged worker turns must not upload or present the same frame again.
    paint({0, 0, int(width), int(height)}, background);
    publish({0, 0, int(width), int(height)});
    advance_generation_on_read = true;
    service_display();
    assert(cpu_uploads == 1 && cpu_presents == 1 && state.cpu_visible && !state.cpu_rebuild_pending);
    sht_img = nullptr;
    cpu_recovery_enabled = false;

    g2d_surface_release(state.composed_surface);
    g2d_surface_release(state.overlay_surface);
    g2d_surface_release(state.overlay_output);
    g2d_surface_release(state.surface);
    state = {};
    device.remove();
    assert(live_allocations == 0);
    std::printf("composed overlay format=%u native_presents=matched downloads=0 stale_cpu_presents=0\n", native_format);
}

void blackwell_display_handoff()
{
    FrameBufferConfig firmware{nullptr, width + 4, width, height, kBGRR};
    const auto reset = [&] {
        state = {};
        state.firmware = &firmware;
        state.output = Output::None;
        state.nvidia_stage = NvidiaStage::Starting;
        nvidia_paint_enabled = false;
        live_paint_enabled = false;
        state.framebuffer_generation = 37;
        state.overlay_generation = 93;
        nvidia_ready = false;
        mirror_ok = true;
        mirror_calls = nvidia_install_calls = resync_requests = 0;
        sht_img = reinterpret_cast<SHEET_INFO *>(&firmware);
    };
    reset();
    graphics_gpu_service();
    assert(state.output == Output::None && state.nvidia_stage == NvidiaStage::Starting && !mirror_calls);
    nvidia_ready = true;
    nvidia_install_status = G2D_BUSY;
    service_nvidia_display();
    assert(state.output == Output::FirmwareRender && state.nvidia_stage == NvidiaStage::Registering &&
           state.pci.vendor == gpu::nvidia::kVendor);
    assert(!nvidia_paint_enabled && !live_paint_enabled);
    assert(mirror_calls == 1 && nvidia_install_calls == 1 && !resync_requests);
    nvidia_install_status = G2D_OK;
    service_nvidia_display();
    assert(state.output == Output::Accelerated && state.nvidia_stage == NvidiaStage::Inactive);
    assert(nvidia_paint_enabled && live_paint_enabled);
    assert(mirror_calls == 1 && nvidia_install_calls == 2 && resync_requests == 1);
    assert(state.framebuffer_generation == UINT64_MAX && state.overlay_generation == UINT64_MAX);
    sht_img = nullptr;
    std::puts("PASS the desktop worker observes NVIDIA startup and publishes its display after registration");
}

void vega_display_handoff()
{
    FrameBufferConfig firmware{nullptr, width + 4, width, height, kBGRR};
    const auto reset = [&] {
        state = {};
        state.firmware = &firmware;
        state.output = Output::None;
        state.vega_display_pending = true;
        live_paint_enabled = false;
        vega_startup_status = G2D_PENDING;
        vega_register_status = vega_install_status = G2D_OK;
        gpu::amd::vega.binding = G2D_OK;
        perf_renderer_vendor = perf_renderer_device = 0;
        clock_ns = 100;
        mirror_ok = true;
        mirror_calls = vega_install_calls = vega_register_calls = vega_stop_calls = resync_requests = 0;
        sht_img = reinterpret_cast<SHEET_INFO *>(&firmware);
    };
    reset();
    graphics_gpu_service();
    assert(state.output == Output::None && state.vega_display_pending && !mirror_calls);
    assert(!perf_renderer_vendor && !perf_renderer_device);
    vega_startup_status = G2D_OK;
    vega_register_status = G2D_BUSY;
    vega_install_status = G2D_BUSY;
    service_vega_display();
    assert(state.output == Output::FirmwareCpu && state.vega_display_pending && !state.registered);
    assert(mirror_calls == 1 && vega_register_calls == 1 && !vega_install_calls);
    assert(!perf_renderer_vendor && !perf_renderer_device && !live_paint_enabled);
    clock_ns += G2D_DEVICE_TIMEOUT_NS - 1;
    vega_register_status = G2D_OK;
    service_vega_display();
    assert(state.output == Output::FirmwareRender && state.vega_display_pending && state.pci.vendor == 0x1002);
    assert(!live_paint_enabled);
    assert(perf_renderer_vendor == 0x1002 && perf_renderer_device == 0x687f);
    assert(mirror_calls == 1 && vega_install_calls == 1 && !resync_requests);
    vega_install_status = G2D_OK;
    service_vega_display();
    assert(state.output == Output::Accelerated && !state.vega_display_pending);
    assert(live_paint_enabled);
    assert(mirror_calls == 1 && vega_install_calls == 2 && resync_requests == 1);
    assert(state.framebuffer_generation == UINT64_MAX && state.overlay_generation == UINT64_MAX);

    reset();
    vega_startup_status = G2D_UNSUPPORTED;
    service_vega_display();
    assert(state.output == Output::None && !state.vega_display_pending && !state.registered);
    assert(!perf_renderer_vendor && !perf_renderer_device);
    assert(!mirror_calls && !vega_register_calls && !vega_install_calls && !resync_requests && !vega_stop_calls);

    reset();
    vega_startup_status = G2D_OK;
    mirror_ok = false;
    service_vega_display();
    assert(state.output == Output::None && !state.vega_display_pending && !state.registered);
    assert(mirror_calls == 1 && vega_stop_calls == 1 && !vega_register_calls && !vega_install_calls);
    assert(!perf_renderer_vendor && !perf_renderer_device && !live_paint_enabled);

    reset();
    vega_startup_status = G2D_OK;
    vega_register_status = G2D_BUSY;
    service_vega_display();
    clock_ns += G2D_DEVICE_TIMEOUT_NS;
    service_vega_display();
    assert(state.output == Output::Recovering && !state.vega_display_pending && !state.registered);
    assert(mirror_calls == 1 && vega_register_calls == 2 && !vega_install_calls && !live_paint_enabled);
    assert(!perf_renderer_vendor && !perf_renderer_device);

    reset();
    vega_startup_status = G2D_OK;
    vega_install_status = G2D_DEVICE_LOST;
    service_vega_display();
    assert(state.output == Output::Recovering && state.registered && !state.vega_display_pending);
    assert(!live_paint_enabled);
    assert(mirror_calls == 1 && vega_install_calls == 1 && !resync_requests);

    constexpr uint64_t now = 100;
    constexpr uint64_t start = now + 2000000000ULL;
    auto retired = [&] {
        reset();
        state.pci.vendor = 0x1002;
        state.renderer = &gpu::amd::vega;
        state.output = Output::FirmwareCpu;
        state.mirror = firmware;
        state.vega_display_pending = false;
        vega_restart_calls = vega_register_calls = recoveries = 0;
        vega_channels_retired = true;
        vega_register_status = vega_install_status = G2D_BUSY;
        state.cpu_visible = true;
    };
    for (uint16_t vendor : {gpu::amd::kVendor, gpu::nvidia::kVendor})
    {
        // Even when taking the complete rebuild left a newer partial
        // publication, the next GOP copy must publish the whole scene.
        retired();
        state.pci.vendor = vendor;
        if (vendor == gpu::nvidia::kVendor) state.renderer = &gpu::nvidia::blackwell;
        uint8_t mirror[(width + 4) * height * 4]{};
        uint8_t output[(width + 4) * height * 4]{};
        std::memset(mirror, 0x56, sizeof(mirror));
        firmware.frame_buffer = output;
        state.mirror.frame_buffer = mirror;
        state.frames = 1;
        state.cpu_visible = false;
        state.overlay_generation = 0;
        overlay_visible = false;
        published_damage = {2, 3, 6, 8};
        damage_pending = true;
        ++framebuffer_version;
        clock_ns += 20000000;
        graphics_gpu_service();
        assert(state.cpu_visible && !vega_restart_calls && state.present_stats.full_copies == 1);
        for (uint32_t row = 0; row < height; ++row)
            assert(std::memcmp(output + row * (width + 4) * 4, mirror + row * (width + 4) * 4, width * 4) == 0);
        overlay_visible = true;
        firmware.frame_buffer = nullptr;
    }
    retired();
    service_vega_restart(now);
    state.renderer_stopped = true;
    state.cpu_rebuild_pending = true;
    service_vega_restart(now);
    assert(!state.retry_after && !vega_restart_calls);
    state.cpu_rebuild_pending = false;
    service_vega_restart(now);
    service_vega_restart(start - 1);
    assert(state.retry_after == start && !vega_restart_calls);
    gpu::amd::vega.binding = G2D_BUSY;
    service_vega_restart(start);
    gpu::amd::vega.binding = G2D_DEVICE_LOST;
    service_vega_restart(start + 1);
    assert(state.retry_after == start && !vega_restart_calls && !state.restart_attempts && state.cpu_visible);
    gpu::amd::vega.binding = G2D_OK;
    service_vega_restart(start + 1);
    assert(vega_worker_pending && state.vega_restart_pending && !state.renderer_stopped);
    assert(!vega_register_calls && !live_paint_enabled && state.output == Output::FirmwareCpu);
    vega_worker_pending = false;
    vega_restart_result = G2D_OK;
    service_vega_restart(start + 2);
    assert(!state.registered && vega_register_calls == 1 && !vega_install_calls);
    vega_register_status = G2D_OK;
    service_vega_restart(start + 3);
    assert(state.registered && state.vega_restart_pending && !live_paint_enabled && !resync_requests);
    assert(vega_register_calls == 2 && vega_install_calls == 1 && state.output == Output::FirmwareCpu);
    vega_install_status = G2D_OK;
    service_vega_restart(start + 4);
    assert(state.output == Output::Accelerated && live_paint_enabled && resync_requests == 1);
    assert(vega_restart_calls == 1 && vega_register_calls == 2 && vega_install_calls == 2);
    std::puts("PASS Vega10 waits for the firmware binding before starting a new MEC restart");

    retired();
    state.renderer_stopped = true;
    service_vega_restart(now);
    service_vega_restart(start);
    // Start the admission budget when the private self-test completes.
    const uint64_t ready = start + 2 * G2D_DEVICE_TIMEOUT_NS;
    service_vega_restart(ready - 1);
    assert(state.vega_restart_pending && !vega_register_calls && !recoveries);
    vega_worker_pending = vega_channels_retired = false;
    vega_restart_result = G2D_OK;
    service_vega_restart(ready);
    service_vega_restart(ready + G2D_DEVICE_TIMEOUT_NS - 1);
    assert(state.vega_restart_pending && vega_register_calls == 2 && !recoveries);
    service_vega_restart(ready + G2D_DEVICE_TIMEOUT_NS);
    assert(state.output == Output::Recovering && !state.vega_restart_pending && recoveries == 1);
    assert(!state.registered && vega_register_calls == 3 && !vega_install_calls && !live_paint_enabled);

    retired();
    state.renderer_stopped = true;
    service_vega_restart(now);
    service_vega_restart(start);
    vega_worker_pending = vega_channels_retired = false;
    vega_restart_result = G2D_TIMED_OUT;
    service_vega_restart(start + 1);
    assert(state.output == Output::Recovering && recoveries == 1 && !state.vega_restart_pending);
    assert(!vega_register_calls && !vega_install_calls && !live_paint_enabled && !state.renderer_stopped);
    sht_img = nullptr;
    std::puts("PASS Vega10 asynchronous handoff, unsupported hardware and rejected display");
    std::puts("PASS Vega10 runtime restart waits for complete CPU output and retries display registration");
}

void resident_overlay(uint16_t vendor, uint32_t format)
{
    state = {};
    state.pci.vendor = vendor;
    overlay_visible = true;
    native_format = format;
    const bool bgra = format == G2D_BGRA8888;
    FakeDevice device;
    device.install_native();
    device.fail_download = true;
    const G2DDisplayRegionOps ops{
        {G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayRegionOps), native_present, native_present_damage},
        native_present_regions};
    assert(g2d_register_display(&device, &ops.display) == G2D_OK);
    const G2DRect full{0, 0, width, height}, scene_damage{3, 4, 4, 3};
    const G2DColor accent{7, 29, 203, 255};
    std::vector<uint8_t> mirror(width * height * 4, 0);
    state.mirror  = {mirror.data(), width, width, height, bgra ? PixelFormat::kBGRR : PixelFormat::kRGBR};
    state.surface = surface(native_format, width, height);
    G2DSurface *scene = surface(native_format, width, height);
    auto render = [&](const G2DRect &area, G2DColor color) {
        auto command = fill(scene, color);
        command.rect = area;
        G2DFence *fence{};
        assert(g2d_submit_device_frame(&command, 1, nullptr, 0, &fence) == G2D_OK);
        pump(fence);
        g2d_fence_release(fence);
    };
    auto paint = [&](const SerialOverlayRect &area, G2DColor color) {
        for (int y = area.y1; y < area.y2; ++y)
            for (int x = area.x1; x < area.x2; ++x)
            {
                auto *pixel = mirror.data() + (y * width + x) * 4;
                pixel[0] = bgra ? color.b : color.r;
                pixel[1] = color.g;
                pixel[2] = bgra ? color.r : color.b;
                pixel[3] = color.a;
            }
    };
    auto check_damage = [&](const G2DRect &area) {
        const auto point = device.last_present_damage;
        assert(point.x == area.x && point.y == area.y && point.width == area.width && point.height == area.height);
    };
    const uint32_t overlay_width = uint32_t(overlay_rect.x2 - overlay_rect.x1);
    const uint32_t overlay_height = uint32_t(overlay_rect.y2 - overlay_rect.y1);
    const G2DRect panel{overlay_rect.x1, overlay_rect.y1, overlay_width, overlay_height};
    paint_panel(overlay_color);
    render(full, background);
    assert(graphics_gpu_present_composed(scene, &full) == G2D_PENDING);
    service_display();
    assert(device.presents == 0); // No intermediate undecorated frame.
    assert(graphics_gpu_present_composed(scene, &full) == G2D_OK);
    assert(device.presents == 1 && state.overlay_output_valid && state.composed_surface == scene);
    service_display();
    assert(device.presents == 1); // The panel must not cause another scanout.
    check_damage(full);
    check_pixel(device, 45, 35, overlay_color);

    const auto uploads = device.uploads;
    render(scene_damage, accent);
    assert(graphics_gpu_present_composed(scene, &scene_damage) == G2D_PENDING);
    service_display();
    check_pixel(device, 4, 4, background);
    assert(device.presents == 1 && graphics_gpu_present_composed(scene, &scene_damage) == G2D_OK);
    check_damage(scene_damage);
    check_pixel(device, 4, 4, accent);
    check_pixel(device, 45, 35, overlay_color);
    assert(device.presents == 2 && device.uploads == uploads);

    // Overlay-only updates use the same output, without reading the scene
    // back to the deliberately stale CPU mirror.
    const G2DColor overlay_next{210, 25, 60, 0};
    paint_panel(overlay_next);
    if (vendor == 0x15ad)
    {
        const auto displayed = state.overlay_generation;
        clock_ns += 20000000;
        graphics_gpu_service(true);
        assert(device.presents == 2 && !state.pending && !state.overlay_pending);
        assert(state.overlay_generation == displayed && device.uploads == uploads);
        check_pixel(device, 45, 35, overlay_color);
    }
    service_display();
    assert(device.presents == 3);
    check_damage(panel);
    check_pixel(device, 4, 4, accent);
    check_pixel(device, 45, 35, overlay_next);

    // An overlapping scene update preserves the opaque panel. If a trusted
    // dialog opens during a merge, acknowledge the clean scene instead.
    const G2DRect crossing{panel.x - 1, panel.y + 2, 8, 4};
    render(crossing, accent);
    assert(graphics_gpu_present_composed(scene, &crossing) == G2D_PENDING);
    service_display();
    assert(graphics_gpu_present_composed(scene, &crossing) == G2D_OK);
    check_damage(crossing);
    check_pixel(device, 39, 35, accent);
    check_pixel(device, 45, 35, overlay_next);
    assert(device.uploads == uploads + 1); // Only the new panel content uploaded.
    render(crossing, background);
    assert(graphics_gpu_present_composed(scene, &crossing) == G2D_PENDING);
    permission_displayed = true;
    service_display();
    assert(graphics_gpu_present_composed(scene, &crossing) == G2D_OK);
    assert(!state.overlay_output_valid);
    check_pixel(device, 45, 35, background);
    permission_displayed = false;
    service_display(); // Visibility can change without a new serial record.
    check_pixel(device, 45, 35, overlay_next);

    // A CPU patch published during the merge still has to be applied.
    render(scene_damage, background);
    assert(graphics_gpu_present_composed(scene, &scene_damage) == G2D_PENDING);
    paint({8, 6, 12, 10}, accent);
    published_damage = {8, 6, 12, 10};
    damage_pending = true;
    ++framebuffer_version;
    service_display();
    assert(graphics_gpu_present_composed(scene, &scene_damage) == G2D_OK && damage_pending);
    service_display();
    check_damage({8, 6, 4, 4});
    check_pixel(device, 4, 4, background);
    check_pixel(device, 9, 8, accent);
    check_pixel(device, 45, 35, overlay_next);

    // The worker renders the serial panel between a CPU publication and
    // native display service. The scene must retain the CPU pixels under it.
    const SerialOverlayRect covered_patch{44, 34, 48, 37};
    paint(covered_patch, accent);
    published_damage = {44, 34, 48, 37};
    damage_pending = true;
    ++framebuffer_version;
    paint_panel(overlay_next);
    service_display();
    check_pixel(device, 45, 35, overlay_next);
    check_pixel(device, 9, 8, accent);

    overlay_visible = false;
    const auto published = framebuffer_version;
    service_display();
    assert(framebuffer_version == published); // No read from either live fbdev page.
    check_pixel(device, 45, 35, accent);
    check_pixel(device, 43, 35, background);
    check_pixel(device, 48, 35, background);
    check_pixel(device, 9, 8, accent);

    // The clean CPU patch must survive if a trusted dialog suppresses an
    // accepted decoration before its scanout can be queued.
    overlay_visible = true;
    service_display();
    check_pixel(device, 45, 35, overlay_next);
    const G2DColor retry_patch{65, 123, 171, 255};
    paint(covered_patch, retry_patch);
    published_damage = {44, 34, 48, 37};
    damage_pending = true;
    ++framebuffer_version;
    paint_panel(overlay_color);
    fail_after = 4;
    clock_ns += 20000000;
    graphics_gpu_service();
    fail_after = -1;
    assert(state.overlay_pending && !state.pending);
    permission_displayed = true;
    const auto before = device.presents;
    service_display();
    assert(device.presents == before + 1 && !state.overlay_output_valid);
    check_pixel(device, 45, 35, retry_patch);
    check_pixel(device, 43, 35, background);
    permission_displayed = false;
    service_display();
    check_pixel(device, 45, 35, overlay_color);

    // Denying an optional merge must not discard an otherwise ready GPU
    // scene. Once storage is available, the panel can return on its own.
    render(scene_damage, accent);
    const auto presents_before_failure = device.presents;
    fail_after = 0;
    const auto fallback = graphics_gpu_present_composed(scene, &scene_damage);
    fail_after = -1;
    assert(fallback == G2D_OK && device.presents == presents_before_failure + 1);
    assert(!state.overlay_output_valid && state.composed_surface == scene);
    check_pixel(device, 4, 4, accent);
    check_pixel(device, 45, 35, retry_patch);
    service_display();
    assert(device.presents == presents_before_failure + 2);
    check_pixel(device, 45, 35, overlay_color);

    // Reserve publication from the start of rendering, even for a single
    // region. Fbdev writes during rendering belong to a later presentation.
    const SerialOverlayRect cpu_patch{17, 11, 19, 13};
    const G2DRect frame_damage[] = {scene_damage, crossing};
    assert(!graphics_gpu_begin_composed_update()); // Legacy display owner.
    live_paint_enabled = true;
    for (const uint32_t count : {1U, 2U})
    {
        const bool single_region = count == 1;
        const G2DColor before = single_region ? accent : background;
        const G2DColor after = single_region ? background : accent;
        const G2DColor cpu_color = single_region ? accent : retry_patch;
        const auto previous_presents = device.presents;
        const auto stable_uploads = device.uploads;
        const auto previous_generation = state.framebuffer_generation;
        assert(graphics_gpu_begin_composed_update());
        render(scene_damage, after);
        paint(cpu_patch, cpu_color);
        published_damage = {uint32_t(cpu_patch.x1), uint32_t(cpu_patch.y1), uint32_t(cpu_patch.x2),
                            uint32_t(cpu_patch.y2)};
        damage_pending = true;
        ++framebuffer_version;
        service_display();
        assert(state.composed_update_active && device.presents == previous_presents && damage_pending);
        check_pixel(device, 4, 4, before);

        if (!single_region) render(crossing, accent);
        assert(graphics_gpu_present_composed(scene, frame_damage, count) == G2D_PENDING);
        service_display();
        assert(device.presents == previous_presents && damage_pending);
        assert(graphics_gpu_present_composed(scene, frame_damage, count) == G2D_OK);
        assert(!state.composed_update_active && device.presents == previous_presents + 1 && damage_pending);
        assert(state.framebuffer_generation == previous_generation);
        assert(device.uploads == stable_uploads && native_regions.count == count);
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto &rect = frame_damage[i];
            unsigned matches = 0;
            for (uint32_t j = 0; j < native_regions.count; ++j)
            {
                const auto &candidate = native_regions.regions[j];
                matches += candidate.x == rect.x && candidate.y == rect.y && candidate.width == rect.width &&
                           candidate.height == rect.height;
            }
            assert(matches == 1);
        }
        check_pixel(device, 4, 4, after);
        if (!single_region) check_pixel(device, 39, 35, accent);
        check_pixel(device, 45, 35, overlay_color);
        service_display();
        assert(device.presents == previous_presents + 2 && !damage_pending);
        assert(state.framebuffer_generation == framebuffer_version);
        check_damage({cpu_patch.x1, cpu_patch.y1, 2, 2});
        check_pixel(device, 17, 11, cpu_color);
    }

    const auto completed_presents = device.presents;
    assert(graphics_gpu_begin_composed_update());
    render(scene_damage, background);
    graphics_gpu_invalidate_composed_scene();
    paint_panel(accent);
    service_display();
    assert(!state.composed_update_active && state.cpu_rebuild_pending && device.presents == completed_presents);
    check_pixel(device, 4, 4, accent);
    check_pixel(device, 45, 35, overlay_color);
    assert(device.downloads == 0);
    graphics_gpu_invalidate_composed_scene();
    g2d_surface_release(scene);
    g2d_surface_release(state.overlay_surface);
    g2d_surface_release(state.overlay_output);
    g2d_surface_release(state.surface);
    device.remove();
    assert(live_allocations == 0);
    std::printf("PASS resident overlay vendor=%04x format=%u: one scanout, exact single/multi-region damage, concurrent fbdev, no readback\n",
                unsigned(vendor), format);
}

void virgl_first_repaint_with_pending_output()
{
    state = {};
    native_format = G2D_RGBA8888;
    live_paint_enabled = overlay_visible = permission_displayed = damage_pending = false;
    framebuffer_version = 1;
    FakeDevice device;
    device.install_native(true, true);
    device.fail_download = true;
    const G2DDisplayRegionOps ops{
        {G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayRegionOps), native_present, native_present_damage},
        native_present_regions};
    assert(g2d_register_display(&device, &ops.display) == G2D_OK);
    std::vector<uint8_t> mirror(width * height * 4);
    state.mirror = {mirror.data(), width, width, height, PixelFormat::kRGBR};
    state.firmware = &state.mirror;
    state.surface = surface(native_format, width, height);
    assert(!graphics_gpu_begin_full_composition()); // The PCI ID alone does not select VirGL.
    assert(!graphics_gpu_virgl_active());
    state.renderer = &state.virgl;
    assert(graphics_gpu_virgl_active());
    display_worker = false;
    assert(!graphics_gpu_virgl_active());
    display_worker = true;
    state.output = Output::Recovering;
    assert(!graphics_gpu_virgl_active());
    state.output = Output::Accelerated;

    // The first client paint can arrive while the desktop mirror is still queued.
    // There is no retained scene for subsequent client-only damage to reuse yet.
    clock_ns += 20000000;
    graphics_gpu_service();
    auto *const pending = state.pending;
    assert(pending && g2d_fence_poll(pending) == G2D_PENDING && !state.composed_surface);
    assert(!graphics_gpu_can_present_composed() && graphics_gpu_composed_format() == native_format);
    assert(graphics_gpu_begin_full_composition());
    assert(!graphics_gpu_begin_full_composition() && !graphics_gpu_live_paint_enabled());
    auto *scene = surface(native_format, width, height);
    const auto full = fill(scene, background);
    G2DFence *render = nullptr;
    assert(g2d_submit_device_frame(&full, 1, nullptr, 0, &render) == G2D_OK);
    assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_BUSY);
    assert(state.pending == pending && !device.presents && !state.composed_surface);
    pump(render);
    g2d_fence_release(render);
    assert(state.pending == pending && g2d_fence_poll(pending) == G2D_OK);
    service_display();
    assert(device.presents == 1 && state.composed_full_active && !state.composed_surface);
    check_pixel(device, 4, 4, {0, 0, 0, 0});

    assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_OK);
    graphics_gpu_end_full_composition();
    assert(state.composed_surface == scene);
    assert(graphics_gpu_composed_scene_state() == GraphicsGpuComposedSceneState::Ready);
    assert(!graphics_gpu_live_paint_enabled() && !graphics_gpu_begin_composed_update());
    service_display();
    assert(device.presents == 2 && !device.downloads && !state.composed_present_waiting);
    check_pixel(device, 4, 4, background);
    check_pixel(device, width - 1, height - 1, background);

    graphics_gpu_invalidate_composed_scene();
    g2d_surface_release(scene);
    g2d_surface_release(state.surface);
    device.remove();
    assert(live_allocations == 0);
    std::puts("PASS VirGL first full repaint preserves pending scanout and retains the new scene without live paint");
}

void full_repaint_with_pending_output(uint16_t vendor, uint32_t format)
{
    state = {};
    state.pci.vendor = vendor;
    native_format = format;
    overlay_visible = false;
    live_paint_enabled = false;
    framebuffer_version = 1;
    damage_pending = advance_generation_on_read = false;
    const bool bgra = format == G2D_BGRA8888;
    FakeDevice device;
    device.install_native(true, true);
    device.fail_download = true;
    const G2DDisplayRegionOps ops{
        {G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayRegionOps), native_present, native_present_damage},
        native_present_regions};
    assert(g2d_register_display(&device, &ops.display) == G2D_OK);
    std::vector<uint8_t> mirror(width * height * 4);
    state.mirror = {mirror.data(), width, width, height, bgra ? PixelFormat::kBGRR : PixelFormat::kRGBR};
    state.firmware = &state.mirror;
    state.surface = surface(format, width, height);
    const G2DRect full{0, 0, width, height};
    const G2DColor first{12, 32, 85, 255}, second{63, 17, 119, 255}, third{121, 137, 159, 255};
    const G2DColor patch{231, 97, 24, 255};
    auto render = [](G2DSurface *target, G2DColor color) {
        auto command = fill(target, color);
        G2DFence *fence = nullptr;
        assert(g2d_submit_device_frame(&command, 1, nullptr, 0, &fence) == G2D_OK);
        pump(fence);
        g2d_fence_release(fence);
    };
    auto *initial = surface(format, width, height);
    render(initial, first);
    assert(graphics_gpu_present_composed(initial, &full) == G2D_OK);
    g2d_surface_release(initial);
    assert(!graphics_gpu_begin_full_composition());
    live_paint_enabled = true;

    for (const bool race_on_damage_lock : {false, true})
    {
        const G2DColor old_color = race_on_damage_lock ? second : first;
        const G2DColor new_color = race_on_damage_lock ? third : second;
        auto *previous = state.composed_surface;
        const auto presented = device.presents;
        assert(g2d_submit_present(previous, nullptr, 0, &state.pending) == G2D_OK);
        assert(!graphics_gpu_can_present_composed() && graphics_gpu_composed_format() == format);
        const uint64_t captured_generation = framebuffer_version;
        assert(graphics_gpu_begin_full_composition());
        auto *next = surface(format, width, height);
        assert(graphics_gpu_present_composed(next, &full) == G2D_BUSY);

        auto *const pixel = mirror.data() + (size_t(11) * width + 17) * 4;
        pixel[0] = bgra ? patch.b : patch.r;
        pixel[1] = patch.g;
        pixel[2] = bgra ? patch.r : patch.b;
        pixel[3] = patch.a;
        published_damage = {17, 11, 18, 12};
        damage_exact = true;
        damage_complete = false;
        if (!race_on_damage_lock)
        {
            damage_pending = true;
            ++framebuffer_version;
        }
        render(next, new_color);
        service_display();
        assert(device.presents == presented + 1 && state.composed_surface == previous);
        check_pixel(device, 4, 4, old_color);
        if (race_on_damage_lock)
        {
            damage_pending = true;
            advance_generation_on_read = true;
        }
        assert(graphics_gpu_present_composed(next, &full) == G2D_OK);
        graphics_gpu_end_full_composition();
        assert(state.composed_surface == next && state.framebuffer_generation == captured_generation);
        assert((state.composed_damage.count != 0) == race_on_damage_lock && damage_pending != race_on_damage_lock);
        check_pixel(device, 17, 11, new_color);
        service_display();
        assert(device.presents == presented + 3 && !damage_pending && !state.composed_damage.count &&
               state.framebuffer_generation == framebuffer_version && !device.downloads);
        check_pixel(device, 17, 11, patch);
        check_pixel(device, 4, 4, new_color);
        g2d_surface_release(next);
    }
    auto *const retained = state.composed_surface;
    // A new transfer surface has no video-memory copy or upload history.
    g2d_surface_release(state.surface);
    state.surface = surface(format, width, height);
    const G2DRect corners[] = {{0, 0, 2, 2}, {int32_t(width - 2), int32_t(height - 2), 2, 2}};
    const G2DColor point_colors[] = {{137, 61, 19, 255}, {71, 141, 215, 255}};
    G2DSurface *staged_corners[2]{};
    for (const bool panel_visible : {false, true})
    {
        if (panel_visible)
        {
            overlay_visible = true;
            paint_panel(overlay_color);
            service_display();
        }
        const auto before = device.presents;
        G2DDeviceStats device_before{}, device_after{};
        assert(g2d_device_stats(&device_before) == G2D_OK);
        for (size_t i = 0; i < 2; ++i)
        {
            const auto &rect = corners[i];
            const auto &color = point_colors[(i + unsigned(panel_visible)) % 2];
            for (uint32_t y = 0; y < rect.height; ++y)
                for (uint32_t x = 0; x < rect.width; ++x)
                {
                    auto *pixel = mirror.data() + ((size_t(rect.y + y) * width + rect.x + x) * 4);
                    pixel[0] = bgra ? color.b : color.r;
                    pixel[1] = color.g;
                    pixel[2] = bgra ? color.r : color.b;
                    pixel[3] = color.a;
                }
            assert(published_regions.add_exact(rect));
        }
        published_damage = {0, 0, width, height}; // The legacy union spans untouched pixels.
        damage_pending = true;
        damage_exact = damage_complete = false;
        ++framebuffer_version;
        service_display();
        assert(device.presents == before + 1 && state.composed_surface == retained && !device.downloads);
        assert(state.framebuffer_generation == framebuffer_version && native_regions.count == 2);
        assert(g2d_device_stats(&device_after) == G2D_OK &&
               device_after.native_batches == device_before.native_batches + 1);
        const uint64_t uploaded = device_after.upload_bytes - device_before.upload_bytes;
        std::fprintf(stderr, "FBDEV_PATCH_UPLOAD vendor=%04x panel=%u bytes=%llu\n",
                     unsigned(vendor), unsigned(panel_visible), (unsigned long long)uploaded);
        assert(uploaded == 2 * 2 * 2 * 4);
        for (size_t i = 0; i < 2; ++i)
        {
            auto *const staging = state.composed_patch_surfaces[i];
            if (panel_visible)
                assert(staged_corners[i] == staging);
            else
                staged_corners[i] = staging;
            G2DSurfaceDesc desc{};
            assert(g2d_surface_describe(staging, &desc) == G2D_OK && desc.width == 2 && desc.height == 2);
            const auto &rect = corners[i];
            unsigned found = 0;
            for (uint32_t j = 0; j < native_regions.count; ++j)
            {
                const auto &r = native_regions.regions[j];
                found += r.x == rect.x && r.y == rect.y && r.width == rect.width && r.height == rect.height;
            }
            assert(found == 1);
            check_pixel(device, rect.x, rect.y, point_colors[(i + unsigned(panel_visible)) % 2]);
        }
        check_pixel(device, 21, 14, third);
        if (panel_visible) check_pixel(device, 45, 35, overlay_color);
    }

    // Large overlapping coverage must not pin multiple screen-sized
    // staging surfaces. A failed small allocation can use the same fallback.
    G2DDamage large{};
    assert(large.add_exact({0, 0, width, height * 3 / 4}));
    assert(large.add_exact({0, 0, width * 3 / 4, height}));
    assert(large.count == 2);
    G2DCommand fallback[G2D_DISPLAY_MAX_REGIONS]{};
    const auto input = mirror_view();
    assert(prepare_composed_patches(fallback, retained, input, large) == G2D_OK);
    assert(fallback[0].src == state.surface && fallback[1].src == state.surface);
    for (auto *slot : state.composed_patch_surfaces) assert(!slot);
    G2DDamage small{};
    assert(small.add_exact({11, 9, 6, 3}));
    fail_after = 0;
    assert(prepare_composed_patches(fallback, retained, input, small) == G2D_OK);
    fail_after = -1;
    assert(fallback[0].src == state.surface && fallback[0].rect.x == 11 && fallback[0].rect.y == 9);
    for (auto *slot : state.composed_patch_surfaces) assert(!slot);

    graphics_gpu_invalidate_composed_scene();
    g2d_surface_release(state.overlay_surface);
    g2d_surface_release(state.overlay_output);
    g2d_surface_release(state.surface);
    device.remove();
    assert(live_allocations == 0);
    std::printf("PASS independent full repaint vendor=%04x preserves late framebuffer pixels without readback\n",
                unsigned(vendor));
    std::printf("PASS disjoint fbdev vendor=%04x exact two-region scanout with or without panel and no readback\n",
                unsigned(vendor));
    std::printf("PASS cropped fbdev vendor=%04x reused patch surfaces and bounded large or failed staging\n",
                unsigned(vendor));
}

void queued_scanout_busy(uint16_t vendor, bool suppress_panel)
{
    state = {};
    state.pci.vendor = vendor;
    live_paint_enabled = true;
    framebuffer_version = overlay_version = 1;
    overlay_visible = permission_displayed = damage_pending = native_present_busy = false;
    recoveries = resync_requests = 0;
    native_format = G2D_RGBA8888;
    FakeDevice device;
    device.install_native(true, true);
    device.fail_download = true;
    const G2DDisplayRegionOps ops{
        {G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayRegionOps), native_present, native_present_damage},
        native_present_regions};
    assert(g2d_register_display(&device, &ops.display) == G2D_OK);
    std::vector<uint8_t> mirror(width * height * 4);
    state.mirror = {mirror.data(), width, width, height, PixelFormat::kRGBR};
    state.surface = surface(native_format, width, height);
    G2DSurface *scene = surface(native_format, width, height);
    const auto full = fill(scene, background);
    G2DFence *rendered = nullptr;
    assert(g2d_submit_device_frame(&full, 1, nullptr, 0, &rendered) == G2D_OK);
    pump(rendered);
    g2d_fence_release(rendered);
    assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_OK && device.presents == 1);

    auto publish = [&](const G2DRect &rect, G2DColor color) {
        G2DSurfaceView view = mirror_view();
        view.access = G2D_ACCESS_WRITE;
        assert(g2d_fill_rect(&view, &rect, color) == G2D_OK);
        published_damage = {uint32_t(rect.x), uint32_t(rect.y), uint32_t(rect.x) + rect.width,
                            uint32_t(rect.y) + rect.height};
        damage_pending = true;
        ++framebuffer_version;
    };
    const G2DRect first{6, 7, 4, 3}, late{41, 34, 5, 2};
    const G2DColor first_color{119, 9, 151, 255}, late_color{23, 173, 67, 255};
    publish(first, first_color);
    if (suppress_panel)
    {
        overlay_visible = true;
        paint_panel(overlay_color);
    }
    native_present_busy = true;
    clock_ns += 20000000;
    graphics_gpu_service();
    assert(state.pending && !state.overlay_pending);
    pump(state.pending, G2D_BUSY);
    const auto submissions = device.native_submits;
    const auto generation = g2d_surface_content_version(scene);
    graphics_gpu_service();
    if (state.output != Output::Accelerated)
        std::fprintf(stderr, "queued scanout busy vendor=%04x entered recovery\n", unsigned(vendor));
    assert(state.output == Output::Accelerated && state.composed_surface == scene);
    assert(g2d_driver_capabilities() && !state.present_stats.present_failures && !recoveries && !resync_requests);
    assert(!state.pending && !state.overlay_pending && device.presents == 1);
    check_pixel(device, first.x, first.y, background);

    if (suppress_panel)
    {
        // The pending layer merge has completed. Suppress its panel and
        // consume the framebuffer write that arrived during the retry.
        permission_displayed = true;
        publish(late, late_color);
    }
    native_present_busy = false;
    service_display();
    assert(state.framebuffer_generation == framebuffer_version && !damage_pending);
    assert(state.output == Output::Accelerated && state.composed_surface == scene && !state.overlay_output_valid);
    assert(device.presents == 2 && !device.downloads && !state.present_stats.present_failures && !recoveries);
    assert(device.native_submits == submissions + unsigned(suppress_panel));
    assert(g2d_surface_content_version(scene) == generation + unsigned(suppress_panel));
    assert(native_regions.count == 1 && native_regions.regions[0].width == width &&
           native_regions.regions[0].height == height);
    check_pixel(device, first.x, first.y, first_color);
    check_pixel(device, late.x, late.y, suppress_panel ? late_color : background);
    check_pixel(device, 45, 40, background);
    check_pixel(device, 20, 21, background);
    graphics_gpu_invalidate_composed_scene();
    g2d_surface_release(scene);
    g2d_surface_release(state.overlay_surface);
    g2d_surface_release(state.overlay_output);
    g2d_surface_release(state.surface);
    device.remove();
    assert(!live_allocations);
    std::printf("PASS queued scanout retry vendor=%04x late_patch=%d native_output=1 recoveries=0 readbacks=0\n",
                unsigned(vendor), suppress_panel);
}

enum class ComposedBacklog
{
    Normal,
    ScanoutBusy,
    ShowQueuedPanel,
    HideQueuedPanel,
    HideCompletedPanel
};

void composed_present_behind_paints(uint16_t vendor, ComposedBacklog scenario)
{
    state = {};
    state.pci.vendor = vendor;
    state.restored_frame_pending = vendor == gpu::nvidia::kVendor;
    state.restart_attempts = state.restored_frame_pending ? 1 : 0;
    restored_frames = 0;
    live_paint_enabled = vendor != 0x1af4;
    if (vendor == 0x1af4) state.renderer = &state.virgl;
    framebuffer_version = overlay_version = 1;
    overlay_visible = permission_displayed = damage_pending = native_present_busy = false;
    recoveries = resync_requests = 0;
    native_format = G2D_RGBA8888;
    FakeDevice device;
    device.install_native(true, true);
    device.fail_download = true;
    const G2DDisplayRegionOps ops{
        {G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayRegionOps), native_present, native_present_damage},
        native_present_regions};
    assert(g2d_register_display(&device, &ops.display) == G2D_OK);
    std::vector<uint8_t> mirror(width * height * 4);
    state.mirror = {mirror.data(), width, width, height, PixelFormat::kRGBR};
    state.surface = surface(native_format, width, height);
    G2DSurface *scene = surface(native_format, width, height);
    G2DSurface *window = surface(native_format, 13, 7);
    const auto full = fill(scene, background);
    const auto paint = fill(window, overlay_color);
    G2DFence *render = nullptr;
    assert(g2d_submit_device_frame(&full, 1, nullptr, 0, &render) == G2D_OK);
    pump(render);
    g2d_fence_release(render);
    assert(graphics_gpu_begin_full_composition());

    const bool shown = scenario == ComposedBacklog::ShowQueuedPanel;
    const bool panel = shown || scenario == ComposedBacklog::HideQueuedPanel ||
                       scenario == ComposedBacklog::HideCompletedPanel;
    if (panel)
    {
        overlay_visible = true;
        paint_panel(overlay_color);
        assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_PENDING);
        pump(state.direct_output.merge);
    }
    G2DFence *before = nullptr, *after = nullptr;
    assert(g2d_submit_device_frame(&paint, 1, nullptr, 0, &before) == G2D_OK);
    fail_after = 0; // The optional FIFO submission can fail to allocate its fence.
    assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_BUSY);
    fail_after = -1;
    assert(!state.composed_surface && !state.present_stats.queued_presents);
    assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_PENDING);
    assert(g2d_submit_device_frame(&paint, 1, nullptr, 0, &after) == G2D_OK);
    assert(!graphics_gpu_can_present_composed());
    assert(state.present_stats.queued_presents == 1);
    ++framebuffer_version; // A new CPU generation must not be attributed to this scene.
    permission_displayed = scenario == ComposedBacklog::HideQueuedPanel;
    assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_PENDING);
    assert(!state.composed_surface && !device.presents && !restored_frames);

    native_present_busy = scenario == ComposedBacklog::ScanoutBusy;
    const bool output_on_first_attempt = !native_present_busy && !permission_displayed;
    pump(before);
    assert(!device.presents && g2d_fence_poll(after) == G2D_PENDING);
    g2d_service();
    assert(device.presents == unsigned(output_on_first_attempt) && g2d_fence_poll(after) == G2D_PENDING);
    if (scenario == ComposedBacklog::HideCompletedPanel)
    {
        check_pixel(device, overlay_rect.x1, overlay_rect.y1, overlay_color);
        permission_displayed = true;
    }
    if (shown) state.virgl.pixels += 128; // Scanout completed before the display worker polled the fence.
    if (scenario != ComposedBacklog::Normal && !shown)
    {
        assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_BUSY);
        assert(!state.composed_surface && state.output == Output::Accelerated);
        native_present_busy = false;
        assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_PENDING);
        assert(state.present_stats.queued_presents == 2);
        pump(after);
        g2d_service();
    }
    assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_OK);
    assert(state.composed_surface == scene && !state.restored_frame_pending);
    assert(restored_frames == unsigned(vendor == gpu::nvidia::kVendor));
    assert(state.framebuffer_generation == 1 && state.overlay_generation == (shown ? overlay_version : 0));
    assert(state.overlay_partial_announced == shown);
    assert(device.presents == 1 + unsigned(scenario == ComposedBacklog::HideCompletedPanel));
    check_pixel(device, 20, 21, background);
    check_pixel(device, overlay_rect.x1, overlay_rect.y1, shown ? overlay_color : background);
    overlay_visible = false;
    graphics_gpu_end_full_composition();
    pump(after);
    assert(!device.downloads && !recoveries && !resync_requests);

    g2d_fence_release(before);
    g2d_fence_release(after);
    const unsigned retries = unsigned(state.present_stats.queued_presents) - 1;
    const unsigned displayed = device.presents;
    assert(g2d_submit_device_frame(&paint, 1, nullptr, 0, &before) == G2D_OK);
    assert(graphics_gpu_present_composed(scene, &full.rect) == G2D_PENDING);
    graphics_gpu_invalidate_composed_scene();
    pump(before);
    g2d_service();
    g2d_fence_release(before);
    assert(!state.composed_surface && device.presents == displayed);
    assert(restored_frames == unsigned(vendor == gpu::nvidia::kVendor));
    g2d_surface_release(window);
    g2d_surface_release(scene);
    g2d_surface_release(state.surface);
    g2d_surface_release(state.overlay_surface);
    g2d_surface_release(state.overlay_output);
    device.remove();
    assert(!live_allocations);
    std::printf("PASS composed scanout vendor=%04x queue retries=%u panel suppressed=%u late generation retained "
                "and abandoned presents cancelled without CPU readback\n", unsigned(vendor), retries, unsigned(panel));
}
} // namespace

int main(int argc, char **argv)
{
    if (argc > 1 && std::strcmp(argv[1], "native-panel-oom") == 0)
    {
        panel_memory_pressure_with_desktop_patches(0x10de, G2D_BGRA8888);
        panel_memory_pressure_with_desktop_patches(0x8086, G2D_RGBA8888);
        panel_memory_pressure_with_desktop_patches(0x1002, G2D_BGRA8888);
        panel_memory_pressure_with_desktop_patches(0x10de, G2D_BGRA8888, true);
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "present-behind-paints") == 0)
    {
        composed_present_behind_paints(0x1af4, ComposedBacklog::Normal);
        composed_present_behind_paints(0x1af4, ComposedBacklog::ScanoutBusy);
        composed_present_behind_paints(0x1af4, ComposedBacklog::ShowQueuedPanel);
        composed_present_behind_paints(0x1af4, ComposedBacklog::HideQueuedPanel);
        composed_present_behind_paints(0x1af4, ComposedBacklog::HideCompletedPanel);
        composed_present_behind_paints(0x10de, ComposedBacklog::Normal);
        composed_present_behind_paints(0x8086, ComposedBacklog::Normal);
        composed_present_behind_paints(0x1002, ComposedBacklog::ScanoutBusy);
        composed_present_behind_paints(0x10de, ComposedBacklog::HideQueuedPanel);
        composed_present_behind_paints(0x10de, ComposedBacklog::HideCompletedPanel);
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "queued-scanout-busy") == 0)
    {
        queued_scanout_busy(0x1002, false);
        queued_scanout_busy(0x10de, true);
        queued_scanout_busy(0x8086, false);
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "full-repaint") == 0)
    {
        virgl_first_repaint_with_pending_output();
        full_repaint_with_pending_output(0x10de, G2D_BGRA8888);
        full_repaint_with_pending_output(0x8086, G2D_RGBA8888);
        full_repaint_with_pending_output(0x1002, G2D_BGRA8888);
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "vega-handoff") == 0)
    {
        vega_display_handoff();
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "nvidia-handoff") == 0)
    {
        blackwell_display_handoff();
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "virgl-overlay") == 0)
    {
        resident_overlay(0x1af4, G2D_RGBA8888);
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "vmware-overlay") == 0)
    {
        resident_overlay(0x15ad, G2D_BGRA8888);
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "intel-overlay") == 0)
    {
        resident_overlay(0x8086, G2D_BGRA8888);
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "nvidia-overlay") == 0)
    {
        resident_overlay(0x10de, G2D_BGRA8888);
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "vega-overlay") == 0)
    {
        resident_overlay(0x1002, G2D_BGRA8888);
        return 0;
    }
    if (argc > 1 && (std::strcmp(argv[1], "cursor") == 0 || std::strcmp(argv[1], "timing") == 0))
    {
        const bool cursor = std::strcmp(argv[1], "cursor") == 0;
        direct_frame_completion(false, cursor);
        direct_frame_completion(true, cursor);
        return 0;
    }
    if (argc > 1 && (std::strcmp(argv[1], "direct-overlay-oom") == 0 || std::strcmp(argv[1], "refresh-overlay-oom") == 0))
    {
        optional_panel_memory_pressure(std::strcmp(argv[1], "direct-overlay-oom") == 0);
        std::printf("PASS %s: resident scene preserved and panel restored without readback\n", argv[1]);
        return 0;
    }
    overlay_after_gpu_only_frame(false);
    overlay_after_gpu_only_frame(true);
    std::puts("PASS GPU-only composed scene survives overlay-only display updates without readback");
}
