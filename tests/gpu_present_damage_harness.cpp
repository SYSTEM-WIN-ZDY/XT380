#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <string>

#include <fbdev.h>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_device_frame.h>
#include <graphics/gpu_runtime.h>
#include <graphics/perf.h>
#include <serial_overlay.h>

#include "internal.h"
#include "../kmod/gpu/cursor_handoff.h"
#include "../kmod/gpu/display_patch.h"
#include "../kmod/gpu/intel/intel_gen95.h"
#include "../kmod/gpu/nvidia/boot.h"

namespace gpu::amd {
inline constexpr uint16_t kVendor = 0x1002;
struct VegaBackend
{
    G2DStatus binding{G2D_OK};
    G2DStatus firmware_output_status() const { return binding; }
};
}

namespace gpu::nvidia {
struct NvidiaCopyBackend
{
    G2DStatus binding{G2D_OK};
    G2DStatus firmware_output_status() const { return binding; }
};
}

#include "nvidia_stage.inc"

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

enum class ScenePatchRetry
{
    None,
    Render,
    Present
};

struct G2DFence
{
    G2DSurface *surface{};
    G2DStatus   status{G2D_PENDING};
};

struct CpuOutput
{
    G2DStatus upload(void *, const G2DSurfaceView &, const gpu::DisplayPatch *)
    {
        assert(false);
        return G2D_INVALID;
    }
    G2DStatus present(void *)
    {
        assert(false);
        return G2D_INVALID;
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
    GpuPciDevice            pci{};
    void                   *renderer{};
    struct
    {
        bool firmware_binding_ready{};
        struct
        {
            bool current(const GpuPciDevice &, const G2DRect *) const { assert(false); return false; }
        } firmware_binding;
    } gen95;
    uint64_t                retry_after{};
    CpuOutput               virtio_cpu, vmware_cpu;
    struct {
        bool take_trace(gpu::IntelBatchTime &) { return false; }
        uint64_t dropped_traces() { return 0; }
    } skylake;
    void                   *cpu_scanout{};
    G2DSurface             *surface{};
    G2DFence               *pending{};
    G2DSurface             *composed_surface{}, *overlay_surface{}, *overlay_output{};
    G2DSurface             *composed_patch_surfaces[G2D_DISPLAY_MAX_REGIONS]{};
    G2DFence               *overlay_pending{}, *pending_overlay_merge{};
    G2DDamage               composed_damage{};
    uint64_t                composed_damage_generation{}, overlay_framebuffer_generation{}, overlay_present_generation{};
    bool                    composed_resync_requested{}, overlay_output_pending{};
    bool                    composed_present_waiting{}, retain_overlay_merge{};
    bool                    composed_update_active{}, composed_full_active{};
    bool                    overlay_output_valid{};
    struct
    {
        G2DCommand      commands[G2D_DISPLAY_MAX_REGIONS]{};
        uint64_t        previous_generation{};
        uint32_t        count{};
        ScenePatchRetry phase{};
    } scene_patch_retry;
    struct
    {
        G2DFence         *merge{}, *present{};
        GraphicsPerfStamp performance{};
    } direct_output;
    bool                    cpu_rebuild_pending{};
    uint64_t                cpu_rebuild_generation{};
    GraphicsPerfStamp        pending_performance{};
    struct
    {
        uint64_t started_ns{}, submitted_ns{}, completed_ns{}, generation{};
        bool active{}, presented{};
    } direct_frame;
    GraphicsGpuPresentStats present_stats{};
    Output                  output{Output::Accelerated};
    uint64_t                framebuffer_generation{}, overlay_generation{}, last_attempt{}, frames{};
    uint32_t                restart_attempts{};
    bool selected{true}, announced{}, restored_frame_pending{}, cpu_visible{}, accelerated_copy_valid{};
    NvidiaStage nvidia_stage{};
    bool vega_display_pending{};
};

static TestDisplayState     state;
static gpu::FrameTimingTracker frame_timing;
static gpu::CursorHandoff cursor_handoff;
static std::vector<std::string> timing_lines;
static G2DFence             completion;
static uint64_t             now_ns, framebuffer_version, overlay_version;
static constexpr SerialOverlayRect overlay_bounds{900, 600, 1000, 650};
static constexpr uint32_t overlay_stride = 100 * 4;
static uint8_t overlay_pixels[overlay_stride * 50];
static bool overlay_visible;
static FbdevDamageRect      accumulated_damage;
static bool                 damage_pending, worker = true;
static bool                 nvidia_paint_enabled;
static bool                 live_paint_enabled;
static unsigned             takes, submissions, recoveries;
static G2DStatus            next_submit = G2D_OK;
static uint64_t             capabilities = G2D_CAP_BLIT;
static std::vector<uint8_t> last_frame;
static uint64_t             last_stride;
static void (*after_take)();
struct SHEET_INFO;
static SHEET_INFO *sht_img{};
static void refresh_part_sheet(SHEET_INFO *, int, int, int, int) { assert(false); }
bool graphics_permissions_active() { return false; }
extern "C" bool serial_overlay_present_frame(SerialOverlayFrame *frame)
{
    if (!overlay_visible) return false;
    *frame = {overlay_bounds, overlay_pixels, overlay_stride};
    return true;
}
bool fbdev_take_present_update(FbdevPresentUpdate *) { assert(false); return false; }
bool fbdev_take_present_regions(FbdevPresentRegions *) { assert(false); return false; }
G2DStatus g2d_submit_device_frame(const G2DCommand *, uint32_t, G2DFence *const *, uint32_t, G2DFence **)
{
    assert(false); // GPU-only overlays are exercised by the production-queue fixture.
    return G2D_INVALID;
}

uint64_t gpu_now_ns()
{
    return now_ns++;
}
bool graphics_gpu_is_worker()
{
    return worker;
}
void graphics_gpu_initialize(const FrameBufferConfig &)
{
    assert(false);
}
uint64_t fbdev_present_generation()
{
    return framebuffer_version;
}
uint64_t serial_overlay_present_generation()
{
    return overlay_version;
}
uint64_t g2d_driver_capabilities()
{
    return capabilities;
}

bool fbdev_take_present_damage(FbdevDamageRect *damage)
{
    ++takes;
    if (!damage_pending) return false;
    *damage        = accumulated_damage;
    damage_pending = false;
    if (after_take)
    {
        auto callback = after_take;
        after_take    = nullptr;
        callback();
    }
    return true;
}

G2DStatus g2d_submit_present(G2DSurface *surface, G2DFence *const *, uint32_t, G2DFence **result)
{
    ++submissions;
    *result = nullptr;
    if (next_submit != G2D_OK)
    {
        G2DStatus status = next_submit;
        next_submit      = G2D_OK;
        return status;
    }
    assert(!completion.surface);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(surface, G2D_ACCESS_READ, &map) == G2D_OK);
    const auto *pixels = static_cast<const uint8_t *>(map.view.pixels);
    last_frame.assign(pixels, pixels + map.view.bytes);
    last_stride = map.view.desc.stride_bytes;
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    assert(g2d_surface_reserve(surface));
    g2d_surface_retain(surface);
    completion = {surface, G2D_PENDING};
    *result    = &completion;
    return G2D_OK;
}

G2DStatus g2d_fence_poll(G2DFence *fence)
{
    return fence->status;
}
G2DStatus g2d_fence_cancel(G2DFence *)
{
    assert(false); // This fixture only submits the legacy mirror.
    return G2D_INVALID;
}
void g2d_fence_release(G2DFence *fence)
{
    if (!fence) return;
    assert(fence == &completion && fence->surface);
    g2d_surface_unreserve(fence->surface);
    g2d_surface_release(fence->surface);
    *fence = {};
}

template <class... Args>
void graphics_diagnostics_printf(const char *format, Args... args)
{
    char line[1024];
    std::snprintf(line, sizeof(line), format, args...);
    if (!std::strncmp(line, "FRAME_TIME ", 11)) timing_lines.emplace_back(line);
}

template <typename... Args>
void write_serial_fmt(const char *format, Args... args)
{
    char line[1024];
    if constexpr (sizeof...(Args))
        std::snprintf(line, sizeof(line), format, args...);
    else
        std::snprintf(line, sizeof(line), "%s", format);
    assert(std::strncmp(line, "FRAME_TIME", 10) && std::strncmp(line, "INTEL_BATCH", 11));
}

bool graphics_diagnostics_start() { return true; }
static void begin_recovery()
{
    ++recoveries;
    state.output = Output::Recovering;
}
[[maybe_unused]] static void restart_acceleration(uint64_t)
{
    assert(false);
}
static void service_nvidia_display()
{
    assert(false);
}
static void schedule_nvidia_restart(uint64_t)
{
    assert(state.output == Output::FirmwareCpu);
}
static void service_intel_gen95_display(uint64_t) {}
static void service_vega_restart(uint64_t)
{
    assert(state.output == Output::FirmwareCpu);
}
static void service_vega_display()
{
    assert(false);
}

// Only the display transport, time and damage publisher are adapters. The
// extracted worker/helper and linked Surface/CPU copies are production code.
#include "gpu_present_production.inc"

static void step()
{
    now_ns += 20000000;
    graphics_gpu_service();
}

struct Fixture
{
    static constexpr uint32_t width = 1280, height = 768, pitch = (width + 5) * 4;
    std::vector<uint8_t>      mirror   = std::vector<uint8_t>(pitch * height, 0xa5);
    std::vector<uint8_t>      expected = std::vector<uint8_t>(width * height * 4);
    std::vector<uint8_t>      firmware = std::vector<uint8_t>(pitch * height, 0xcc);
    FrameBufferConfig        firmware_config{};

    Fixture(uint32_t format, uint16_t vendor = 0x15ad)
    {
        assert(!state.surface && !completion.surface);
        state               = {};
        frame_timing = {};
        cursor_handoff = {};
        timing_lines.clear();
        now_ns              = 1000000000;
        framebuffer_version = overlay_version = 1;
        overlay_visible = false;
        accumulated_damage                    = {};
        damage_pending                        = false;
        takes = submissions = recoveries = 0;
        next_submit                      = G2D_OK;
        capabilities                     = G2D_CAP_BLIT;
        worker                           = true;
        after_take                       = nullptr;
        last_frame.clear();
        state.pci.vendor = vendor;
        state.mirror     = {mirror.data(), pitch / 4, width, height,
                        format == G2D_RGBA8888 ? PixelFormat::kRGBR : PixelFormat::kBGRR};
        firmware_config              = state.mirror;
        firmware_config.frame_buffer = firmware.data();
        state.firmware               = &firmware_config;
        const G2DSurfaceDesc desc{width, height, (width + 3) * 4, format, G2D_ALPHA_STRAIGHT};
        assert(g2d_surface_create(&desc, &state.surface) == G2D_OK);
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(state.surface, G2D_ACCESS_WRITE, &map) == G2D_OK);
        std::memset(map.view.pixels, 0xee, map.view.bytes);
        const G2DRect empty{};
        assert(g2d_cpu_end(&map, &empty) == G2D_OK);
        paint({0, 0, width, height}, 3);
        expect({0, 0, width, height});
    }

    ~Fixture()
    {
        if (state.pending)
        {
            g2d_fence_release(state.pending);
            state.pending = nullptr;
        }
        g2d_surface_release(state.surface);
        state.surface = nullptr;
    }

    void paint(FbdevDamageRect rect, uint8_t seed)
    {
        for (uint32_t y = rect.y1; y < rect.y2; ++y)
            for (uint32_t x = rect.x1; x < rect.x2; ++x)
                for (uint32_t channel = 0; channel < 4; ++channel)
                    mirror[y * pitch + x * 4 + channel] = uint8_t(seed + x * 17 + y * 31 + channel * 53);
    }

    void publish(FbdevDamageRect rect)
    {
        if (damage_pending)
        {
            if (rect.x1 < accumulated_damage.x1) accumulated_damage.x1 = rect.x1;
            if (rect.y1 < accumulated_damage.y1) accumulated_damage.y1 = rect.y1;
            if (rect.x2 > accumulated_damage.x2) accumulated_damage.x2 = rect.x2;
            if (rect.y2 > accumulated_damage.y2) accumulated_damage.y2 = rect.y2;
        }
        else
            accumulated_damage = rect;
        damage_pending = true;
        ++framebuffer_version;
    }

    void expect(FbdevDamageRect rect)
    {
        for (uint32_t y = rect.y1; y < rect.y2; ++y)
            for (uint32_t x = rect.x1; x < rect.x2; ++x)
            {
                const uint8_t *pixel = mirror.data() + y * pitch + x * 4;
                if (overlay_visible && x >= overlay_bounds.x1 && x < overlay_bounds.x2 &&
                    y >= overlay_bounds.y1 && y < overlay_bounds.y2)
                    pixel = overlay_pixels + (y - overlay_bounds.y1) * overlay_stride + (x - overlay_bounds.x1) * 4;
                std::memcpy(expected.data() + (y * width + x) * 4, pixel, 4);
            }
    }

    void paint_panel(uint8_t seed)
    {
        overlay_visible = true;
        for (size_t i = 0; i < sizeof(overlay_pixels); ++i)
            overlay_pixels[i] = uint8_t(seed + i * 7);
        ++overlay_version;
    }

    void check_frame()
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            assert(std::memcmp(last_frame.data() + y * last_stride, expected.data() + y * width * 4, width * 4) == 0);
            for (uint32_t x = width * 4; x < last_stride; ++x)
                assert(last_frame[y * last_stride + x] == 0xee);
            for (uint32_t x = width * 4; x < pitch; ++x)
                assert(mirror[y * pitch + x] == 0xa5);
        }
    }

    void finish()
    {
        assert(state.pending);
        completion.status = G2D_OK;
        step();
    }

    void check_firmware()
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            assert(std::memcmp(firmware.data() + y * pitch, expected.data() + y * width * 4, width * 4) == 0);
            for (uint32_t x = width * 4; x < pitch; ++x)
                assert(firmware[y * pitch + x] == 0xcc);
        }
        assert(!submissions && !state.pending); // Firmware output never invokes a native display callback.
    }

    void first()
    {
        step();
        assert(state.pending && state.present_stats.full_copies == 1);
        check_frame();
        finish();
        assert(!state.pending && state.frames == 1);
    }
};

static void test_pixels_and_counters(uint32_t format, uint16_t vendor = 0x15ad, uint64_t caps = G2D_CAP_BLIT)
{
    Fixture fixture(format, vendor);
    capabilities = caps;
    fixture.first();
    const FbdevDamageRect first{7, 8, 31, 29}, second{66, 44, 81, 59};
    const uint64_t        initial_bytes = state.present_stats.copied_bytes;
    fixture.paint(first, 79);
    fixture.paint(second, 117); // Filled but not published until after this frame.
    fixture.publish(first);
    fixture.expect(first);
    step();
    if (state.present_stats.partial_copies != 1)
        std::fprintf(stderr, "GPU mirror vendor=%04x expected partial copy, observed %llu full copies\n",
                     unsigned(vendor), static_cast<unsigned long long>(state.present_stats.full_copies));
    assert(state.present_stats.partial_copies == 1);
    fixture.check_frame();
    assert(state.present_stats.copied_bytes - initial_bytes == uint64_t(31 - 7) * (29 - 8) * 4);
    std::printf("GPU mirror bytes: vendor=%04x format=%u full=%llu partial=%llu\n", unsigned(vendor), format,
                static_cast<unsigned long long>(initial_bytes),
                static_cast<unsigned long long>(state.present_stats.copied_bytes - initial_bytes));
    fixture.finish();
    fixture.publish(second);
    fixture.expect(second);
    step();
    fixture.check_frame();
    fixture.finish();
    const unsigned old_takes = takes, old_submissions = submissions;
    step();
    assert(takes == old_takes && submissions == old_submissions); // Idle stays idle.
    GraphicsGpuPresentStats snapshot{};
    assert(graphics_gpu_present_stats(&snapshot) && !graphics_gpu_present_stats(nullptr));
    assert(snapshot.full_copies == 1 && snapshot.partial_copies == 2 && snapshot.queued_presents == 3);
    assert(snapshot.copied_bytes == state.present_stats.copied_bytes && snapshot.copy_time_ns > 0);
    assert(!snapshot.copy_failures && !snapshot.map_failures && !snapshot.present_failures);
}

static void test_pending_and_map_busy()
{
    Fixture fixture(G2D_RGBA8888);
    worker = false;
    step();
    assert(!takes && !submissions);
    worker = true;
    step();
    const FbdevDamageRect rect{3, 4, 19, 20};
    fixture.paint(rect, 28);
    fixture.publish(rect);
    fixture.expect(rect);
    const unsigned old_takes = takes;
    step();
    assert(takes == old_takes && damage_pending && submissions == 1);
    G2DSurfaceMap busy{};
    assert(g2d_cpu_begin(state.surface, G2D_ACCESS_WRITE, &busy) == G2D_BUSY);
    fixture.finish(); // Completes the first frame and queues the accumulated damage.
    fixture.check_frame();
    fixture.finish();
    assert(g2d_cpu_begin(state.surface, G2D_ACCESS_READ, &busy) == G2D_OK);
    fixture.paint(rect, 41);
    fixture.publish(rect);
    fixture.expect(rect);
    const unsigned before     = takes;
    const uint64_t generation = state.framebuffer_generation;
    step();
    assert(takes == before && damage_pending && !state.pending);
    assert(state.framebuffer_generation == generation && state.present_stats.map_failures == 1);
    assert(g2d_cpu_end(&busy, nullptr) == G2D_OK);
    step();
    fixture.check_frame();
    assert(state.present_stats.partial_copies == 2);
}

static void test_failures_force_complete_retry(uint16_t vendor = 0x15ad, uint64_t caps = G2D_CAP_BLIT)
{
    Fixture fixture(G2D_BGRA8888, vendor);
    capabilities = caps;
    fixture.first();
    const FbdevDamageRect first{8, 9, 20, 21}, second{70, 50, 82, 62};
    fixture.paint(first, 91);
    fixture.publish(first);
    const uint64_t acknowledged = state.framebuffer_generation;
    next_submit                 = G2D_BUSY;
    step();
    assert(!state.pending && !damage_pending && !state.accelerated_copy_valid);
    assert(state.framebuffer_generation == acknowledged && !state.present_stats.present_failures);
    fixture.paint(second, 153);
    fixture.publish(second);
    fixture.expect({0, 0, Fixture::width, Fixture::height});
    step();
    fixture.check_frame();
    assert(state.present_stats.full_copies == 2);
    fixture.finish();

    fixture.paint(first, 56);
    fixture.publish(first);
    auto invalid   = mirror_view();
    invalid.access = 0;
    assert(present_accelerated(invalid, false, {}) == G2D_INVALID);
    assert(!state.accelerated_copy_valid && state.present_stats.copy_failures == 1);
    fixture.paint(second, 67);
    fixture.publish(second);
    fixture.expect({0, 0, Fixture::width, Fixture::height});
    step();
    fixture.check_frame();
    assert(state.present_stats.full_copies == 3);
    completion.status = G2D_DEVICE_LOST;
    step();
    assert(recoveries == 1 && state.output == Output::Recovering && !state.accelerated_copy_valid);
    assert(state.present_stats.present_failures == 1);
    state.output = Output::Accelerated; // Simulate renderer re-admission; the copy must still be complete.
    state.framebuffer_generation = state.overlay_generation = ~uint64_t(0);
    fixture.paint(second, 193);
    fixture.publish(second);
    fixture.expect({0, 0, Fixture::width, Fixture::height});
    step();
    fixture.check_frame();
    assert(state.present_stats.full_copies == 4);
}

static void test_rejected_submission_is_a_failure()
{
    Fixture fixture(G2D_RGBA8888, 0x8086);
    fixture.first();
    const FbdevDamageRect rect{7, 9, 18, 25};
    fixture.paint(rect, 48);
    fixture.publish(rect);
    next_submit = G2D_INVALID;
    step();
    assert(!state.pending && state.present_stats.present_failures == 1 && !state.accelerated_copy_valid);
    fixture.expect({0, 0, Fixture::width, Fixture::height});
    step();
    fixture.check_frame();
    assert(state.present_stats.full_copies == 2 && state.present_stats.present_failures == 1);
    fixture.finish();
}

static void test_overlay_missing_invalid_and_other_backends()
{
    for (const FbdevDamageRect rect : std::array<FbdevDamageRect, 4>{
             {{}, {9, 9, 8, 20}, {0, 0, Fixture::width + 1, Fixture::height}, {3, 5, 22, Fixture::height + 1}}
    })
    {
        Fixture fixture(G2D_RGBA8888);
        fixture.first();
        fixture.paint({4, 4, 20, 20}, 35);
        fixture.publish(rect);
        fixture.expect({0, 0, Fixture::width, Fixture::height});
        step();
        fixture.check_frame();
        assert(state.present_stats.full_copies == 2 && state.present_stats.damage_fallbacks == 1);
    }
    {
        Fixture fixture(G2D_BGRA8888);
        fixture.first();
        fixture.paint({7, 7, 25, 25}, 92);
        ++framebuffer_version; // A producer without a damage record must be conservative.
        fixture.expect({0, 0, Fixture::width, Fixture::height});
        step();
        fixture.check_frame();
        assert(state.present_stats.damage_fallbacks == 1);
        fixture.finish();
        fixture.paint({2, 2, 30, 30}, 131);
        fixture.publish({2, 2, 30, 30});
        fixture.paint_panel(44);
        fixture.expect({0, 0, Fixture::width, Fixture::height});
        step();
        fixture.check_frame();
        assert(state.present_stats.full_copies == 3 && !state.present_stats.partial_copies);
        fixture.finish();
        const uint64_t generation = framebuffer_version;
        fixture.paint_panel(207); // Panel-only updates must leave the mirror alone.
        fixture.expect({0, 0, Fixture::width, Fixture::height});
        step();
        fixture.check_frame();
        assert(framebuffer_version == generation && state.present_stats.full_copies == 4);
    }
    for (uint16_t vendor : {uint16_t(0x1af4), gpu::nvidia::kVendor})
    {
        Fixture fixture(G2D_RGBA8888, vendor);
        fixture.first();
        fixture.paint({2, 3, 20, 30}, 194);
        fixture.publish({2, 3, 20, 30});
        fixture.expect({0, 0, Fixture::width, Fixture::height});
        const unsigned before = takes;
        step();
        fixture.check_frame();
        assert(takes == before && damage_pending && state.present_stats.full_copies == 2);
    }
}

static Fixture *racing_fixture;
static void     publish_during_take()
{
    const FbdevDamageRect rect{61, 41, 73, 53};
    racing_fixture->paint(rect, 239);
    racing_fixture->publish(rect);
}

static void test_publication_during_snapshot()
{
    Fixture fixture(G2D_RGBA8888);
    fixture.first();
    const FbdevDamageRect rect{3, 5, 14, 18};
    fixture.paint(rect, 63);
    fixture.publish(rect);
    fixture.expect(rect);
    racing_fixture            = &fixture;
    after_take                = publish_during_take;
    const uint64_t generation = framebuffer_version;
    step();
    fixture.check_frame();
    assert(state.framebuffer_generation == generation && framebuffer_version == generation + 1 && damage_pending);
    fixture.expect({61, 41, 73, 53});
    fixture.finish();
    fixture.check_frame();
    assert(state.present_stats.partial_copies == 2 && !damage_pending);
}

static void test_cursor_waits_for_visible_scene()
{
    Fixture fixture(G2D_RGBA8888, 0x8086);
    fixture.first();
    fixture.publish({1, 1, 2, 2}); step(); // An older primary present is still in flight.
    cursor_handoff.allow(true);
    cursor_handoff.separate(true);
    graphics_gpu_frame_started(now_ns);
    fixture.publish({0, 0, Fixture::width, Fixture::height});
    gpu::FrameTime full{}; full.full = true;
    graphics_gpu_frame_ready(full);
    assert(!cursor_handoff.visible());
    fixture.finish(); // Retires the old frame, queues the newer cursor-free scene.
    assert(!cursor_handoff.visible() && state.pending);
    fixture.finish();
    assert(cursor_handoff.visible() && !state.pending);
}

static void test_small_compose_policy()
{
    Fixture fixture(G2D_RGBA8888);
    assert(!graphics_gpu_prefer_cpu_compose(0));
    assert(graphics_gpu_prefer_cpu_compose(1));
    assert(graphics_gpu_prefer_cpu_compose(16384));
    assert(!graphics_gpu_prefer_cpu_compose(16385));
    worker = false;
    assert(!graphics_gpu_prefer_cpu_compose(1024));
    worker = true;
    state.output = Output::VmwareCpu;
    assert(!graphics_gpu_prefer_cpu_compose(1024));
    state.output = Output::Accelerated;
    state.pci.vendor = 0x8086;
    state.pci.device = 0x1916;
    assert(graphics_gpu_prefer_copy_groups());
    state.pci.device = 0x1616;
    assert(!graphics_gpu_prefer_copy_groups());
    state.pci.device = 0x1916;
    worker           = false;
    assert(!graphics_gpu_prefer_copy_groups());
    worker       = true;
    state.output = Output::FirmwareRender;
    assert(!graphics_gpu_prefer_copy_groups());
    state.output = Output::Accelerated;
    assert(graphics_gpu_prefer_cpu_compose(1) && graphics_gpu_prefer_cpu_compose(16384));
    assert(!graphics_gpu_prefer_cpu_compose(0) && !graphics_gpu_prefer_cpu_compose(16385));
    for (uint16_t vendor : {uint16_t(0x1af4)})
    {
        state.pci.vendor = vendor;
        assert(!graphics_gpu_prefer_cpu_compose(1024));
    }
}

static void test_peek_mask_policy()
{
    Fixture fixture(G2D_RGBA8888);
    capabilities = G2D_CAP_BLIT | G2D_CAP_COMPOSITE | G2D_CAP_PEEK_MASK;
    state.pci.class_code = 0x030000;
    assert(!graphics_gpu_peek_mask_enabled()); // VMware
    state.pci.vendor = 0x1af4;
    assert(!graphics_gpu_peek_mask_enabled()); // VirGL
    state.pci.vendor = 0x8086;
    for (auto legacy : {0x0416, 0x1916})
    {
        state.pci.device = legacy;
        assert(!graphics_gpu_peek_mask_enabled());
    }
    for (auto gen95 : {0x5917, 0x3ea5, 0x9bc8})
    {
        state.pci.device = gen95;
        assert(graphics_gpu_peek_mask_enabled());
    }
    state.pci.vendor = gpu::amd::kVendor;
    state.pci.device = 0x687f;
    assert(graphics_gpu_peek_mask_enabled());
    state.pci.vendor = gpu::nvidia::kVendor;
    state.pci.device = 0x2d05;
    assert(!graphics_gpu_peek_mask_enabled());
    nvidia_paint_enabled = true;
    assert(graphics_gpu_peek_mask_enabled());
    worker = false;
    assert(!graphics_gpu_peek_mask_enabled());
    worker = true;
    state.output = Output::FirmwareRender;
    assert(!graphics_gpu_peek_mask_enabled());
    state.output = Output::Accelerated;
    capabilities = G2D_CAP_BLIT | G2D_CAP_COMPOSITE;
    assert(!graphics_gpu_peek_mask_enabled());
    nvidia_paint_enabled = false;
}

static void test_firmware_pixels_and_health()
{
    for (const auto output : {Output::FirmwareCpu, Output::FirmwareRender})
        for (uint32_t format : {G2D_RGBA8888, G2D_BGRA8888})
        {
            Fixture fixture(format, 0x8086);
            state.output = output;
            step();
            fixture.check_firmware();
            assert(state.present_stats.full_copies == 1 && state.frames == 1);
            const FbdevDamageRect first{7, 8, 31, 29}, later{61, 41, 73, 53};
            fixture.paint(first, 73);
            fixture.paint(later, 97); // Unpublished pixels must remain absent from the scanout.
            fixture.publish(first);
            fixture.expect(first);
            const uint64_t before = state.present_stats.copied_bytes;
            step();
            fixture.check_firmware();
            assert(state.present_stats.partial_copies == 1);
            assert(state.present_stats.copied_bytes - before == uint64_t(31 - 7) * (29 - 8) * 4);
            fixture.publish(later);
            fixture.expect(later);
            step();
            fixture.check_firmware();
            const auto old_takes = takes;
            step();
            assert(takes == old_takes); // No idle copies.

            fixture.paint(first, 144);
            ++framebuffer_version; // A producer without damage needs a full copy.
            fixture.expect({0, 0, Fixture::width, Fixture::height});
            step();
            fixture.check_firmware();
            assert(state.present_stats.full_copies == 2);
            fixture.paint(later, 177);
            fixture.publish({0, 0, Fixture::width + 1, Fixture::height});
            fixture.expect({0, 0, Fixture::width, Fixture::height});
            step();
            fixture.check_firmware();
            assert(state.present_stats.full_copies == 3 && state.present_stats.damage_fallbacks >= 1);
            fixture.paint(first, 202);
            fixture.publish(first);
            fixture.paint_panel(190);
            fixture.expect({0, 0, Fixture::width, Fixture::height});
            step();
            fixture.check_firmware();
            assert(state.present_stats.full_copies == 4);

            // Draw through the covered region and see the panel, then
            // suppress it without a new fbdev publication and see the patch.
            const FbdevDamageRect covered{905, 604, 909, 616};
            fixture.paint(covered, 122);
            fixture.publish(covered);
            fixture.expect(covered);
            step();
            fixture.check_firmware();
            const auto generation = framebuffer_version;
            overlay_visible = false;
            fixture.expect({0, 0, Fixture::width, Fixture::height});
            step();
            fixture.check_firmware();
            assert(framebuffer_version == generation && state.present_stats.full_copies == 5);

            auto invalid   = mirror_view();
            invalid.access = 0;
            assert(present_firmware(invalid, nullptr, {}) == G2D_INVALID);
            assert(state.present_stats.copy_failures == 1);
            capabilities = 0;
            step();
            assert(recoveries == (output == Output::FirmwareRender ? 1U : 0U));
            if (output == Output::FirmwareRender) assert(state.output == Output::Recovering);
        }
}

template <class Backend>
static void test_cpu_output_requires_current_binding(uint16_t vendor, G2DStatus unbound)
{
    Fixture fixture(G2D_BGRA8888, vendor);
    Backend backend{};
    state.renderer = &backend;
    state.output = Output::FirmwareCpu;
    step();
    assert(state.frames == 1 && state.cpu_visible);
    fixture.check_firmware();
    const auto previous = fixture.firmware;
    const FbdevDamageRect changed{0, 0, 16, 16};
    fixture.paint(changed, 83);
    fixture.publish(changed);
    fixture.expect(changed);
    const auto shown_generation = state.framebuffer_generation;
    backend.binding = unbound;
    step();
    assert(state.output == Output::FirmwareCpu && fixture.firmware == previous && state.frames == 1 &&
           !state.cpu_visible && !damage_pending && state.framebuffer_generation == shown_generation);
    const FbdevDamageRect newer{30, 42, 71, 53};
    fixture.paint(newer, 137);
    fixture.publish(newer);
    fixture.expect(newer);
    backend.binding = G2D_OK;
    step();
    assert(state.frames == 2 && state.cpu_visible &&
           state.present_stats.full_copies == 2 && !state.present_stats.partial_copies);
    fixture.check_firmware();
    std::printf("PASS CPU GOP binding vendor=%04x deferred=%d recovered both updates in one complete frame\n",
                unsigned(vendor), int(unbound));
}

static void test_frame_time_handoff()
{
    Fixture fixture(G2D_RGBA8888, 0x8086);
    gpu::FrameTime frame{};
    frame.request.add(now_ns - 5000000, true);
    frame.started_ns = now_ns - 4000000;
    frame.ready_ns = now_ns;
    frame.width = Fixture::width;
    frame.height = Fixture::height;
    frame.full = true;
    graphics_gpu_frame_ready(frame);
    step();
    assert(state.pending && timing_lines.empty());
    frame.request = {};
    frame.request.add(now_ns, false);
    frame.started_ns = frame.ready_ns = now_ns;
    frame.full = false;
    fixture.publish({0, 0, Fixture::width, Fixture::height});
    graphics_gpu_frame_ready(frame);
    step(); // A newer frame cannot retire the pending older timing record.
    assert(timing_lines.empty());
    fixture.finish();
    assert(timing_lines.empty());
    fixture.finish();
    assert(timing_lines.empty()); // Completion does not cause extra overlay rendering during sampling.
    now_ns += 600000000;
    step();
    assert(timing_lines.size() == 2 && timing_lines[0].find("kind=full") != std::string::npos);
    assert(timing_lines[0].find("endpoint=gpu-fence-observed") != std::string::npos);
    assert(timing_lines.size() == 2 && timing_lines[1].find("kind=large") != std::string::npos);
    assert(timing_lines[1].find("status=0") != std::string::npos);
}

static void test_legacy_frame_time_completion()
{
    Fixture fixture(G2D_RGBA8888, 0x8086);
    state.output = Output::None;
    gpu::FrameTime frame{};
    frame.request.add(now_ns - 5000000, true);
    frame.started_ns = now_ns - 4000000;
    frame.ready_ns = now_ns;
    frame.width = Fixture::width;
    frame.height = Fixture::height;
    frame.full = true;
    graphics_gpu_frame_ready(frame);
    assert(!state.pending && !submissions && timing_lines.empty());
    now_ns += 600000000;
    step();
    assert(timing_lines.size() == 1);
    assert(timing_lines[0].find("endpoint=cpu-copy-complete") != std::string::npos);
    assert(timing_lines[0].find("total_us=5000 ") != std::string::npos);
    assert(timing_lines[0].find("ready_to_submit_us=0 ") != std::string::npos);
    assert(timing_lines[0].find("present_observed_us=0 ") != std::string::npos);
}

int main()
{
    test_frame_time_handoff();
    test_legacy_frame_time_completion();
    test_pixels_and_counters(G2D_RGBA8888);
    test_pixels_and_counters(G2D_BGRA8888);
    test_pixels_and_counters(G2D_RGBA8888, 0x8086);
    test_pixels_and_counters(G2D_BGRA8888, 0x8086);
    constexpr uint64_t nvidia_caps = G2D_CAP_BLIT | G2D_CAP_PRESENT_REGIONS;
    test_pixels_and_counters(G2D_RGBA8888, gpu::nvidia::kVendor, nvidia_caps);
    test_pixels_and_counters(G2D_BGRA8888, gpu::nvidia::kVendor, nvidia_caps);
    test_pending_and_map_busy();
    test_failures_force_complete_retry();
    test_failures_force_complete_retry(gpu::nvidia::kVendor, nvidia_caps);
    test_rejected_submission_is_a_failure();
    test_overlay_missing_invalid_and_other_backends();
    test_publication_during_snapshot();
    test_cursor_waits_for_visible_scene();
    test_small_compose_policy();
    test_peek_mask_policy();
    test_firmware_pixels_and_health();
    test_cpu_output_requires_current_binding<gpu::nvidia::NvidiaCopyBackend>(gpu::nvidia::kVendor, G2D_DEVICE_LOST);
    test_cpu_output_requires_current_binding<gpu::amd::VegaBackend>(gpu::amd::kVendor, G2D_BUSY);
    test_cpu_output_requires_current_binding<gpu::amd::VegaBackend>(gpu::amd::kVendor, G2D_DEVICE_LOST);
    std::puts("GPU present damage: pixels/padding, partial byte counts, idle/pending leases, retries, overlay, "
              "recovery and concurrent publication PASS");
}
