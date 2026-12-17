// Real Intel adapters, G2D FIFO and extracted production display-worker code.
// PCI/MMIO/command execution remains an independent model, not real silicon.
#include "../kmod/gpu/cursor_handoff.h"
#include "../kmod/gpu/display_patch.h"
#include "../kmod/gpu/intel/intel_skylake_device.h"
#include <fbdev.h>
#include <graphics/gpu_runtime.h>
#include <graphics/accel2d_damage.h>
#include <serial_overlay.h>

// The original entry point is not executed; renaming it removes C++'s special
// implicit return rule for main in the pre-existing Haswell fixture.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreturn-type"
#define main existing_intel_owner_main
#if XJ380_RUNTIME_SKYLAKE
#include "intel_skylake_device_harness.cpp"
#else
#include "intel_device_harness.cpp"
namespace gpu {
#include "intel_runtime_skylake_selector.inc"
bool SkylakeFirmwareBinding::current(const GpuPciDevice &, const G2DRect *) const
{
    assert(false && "Haswell must not validate an Intel Gen9.5 firmware binding");
    return false;
}
} // namespace gpu
#endif
#undef main
#pragma GCC diagnostic pop

struct UnusedExternalRenderer
{
    struct StopResult { G2DStatus status; };
    StopResult stop() { assert(false); return {G2D_INVALID}; }
    G2DStatus firmware_output_status() const { assert(false); return G2D_INVALID; }
};
namespace gpu::nvidia {
inline constexpr uint16_t kVendor = 0x10de;
using NvidiaCopyBackend = UnusedExternalRenderer;
}
namespace gpu::amd {
inline constexpr uint16_t kVendor = 0x1002;
using VegaBackend = UnusedExternalRenderer;
}

namespace {
#include "intel_gen95_stage.inc"

template <class Backend, bool Skylake> struct DisplayRuntime
{
    struct OwnerSlot
    {
        Backend *owner{};
        unsigned registrations{}, displays{};
        bool block_registration{}, block_display{}, legacy_display{};
        G2DStatus install(bool include_display = false)
        {
            ++registrations;
            if (block_registration) return G2D_BUSY;
            if constexpr (Skylake) return owner->install(include_display && !legacy_display);
            return owner->install();
        }
        G2DStatus install_display()
        {
            ++displays;
            return block_display ? G2D_BUSY : owner->install_display();
        }
        G2DStatus stop()
        {
            assert(owner);
            return owner->stop();
        }
        bool firmware_output_preserved()
        {
            assert(owner);
            return owner->firmware_output_preserved();
        }
        bool firmware_output_restored()
        {
            assert(owner);
            return owner->firmware_output_restored();
        }
        bool composite_ready() const
        {
            if constexpr (Skylake) return owner->composite_ready();
            return false;
        }
        bool firmware_device_copy() const
        {
            if constexpr (Skylake) return owner->firmware_device_copy();
            return false;
        }
        bool take_trace(gpu::IntelBatchTime &sample)
        {
            if constexpr (Skylake)
                return owner && owner->take_trace(sample);
            return false;
        }
        uint64_t dropped_traces()
        {
            if constexpr (Skylake)
                return owner ? owner->dropped_traces() : 0;
            return 0;
        }
    };
    struct UnusedOutput
    {
        template <class... Args> G2DStatus start(Args &&...)
        {
            assert(false && "An Intel runtime must not bind another device");
            return G2D_INVALID;
        }
        template <class... Args> G2DStatus restart(Args &&... args) { return start(args...); }
        template <class... Args> G2DStatus stop(Args &&... args) { return start(args...); }
        template <class... Args> G2DStatus create(Args &&... args) { return start(args...); }
        template <class... Args> G2DStatus upload(Args &&... args) { return start(args...); }
        template <class... Args> G2DStatus present(Args &&... args) { return start(args...); }
        template <class... Args> G2DStatus present_cpu(Args &&... args) { return start(args...); }
        uint64_t partial_scanout_pixels() const { assert(false); return 0; }
    };

#include "intel_runtime_state.inc"

    DisplayState state;
    gpu::FrameTimingTracker frame_timing;
    gpu::CursorHandoff cursor_handoff;
    void *sht_img{this};
    uint64_t framebuffer_version{1}, overlay_version{1};
    unsigned rebuild_requests{};
    unsigned startup_workers{}, restart_workers{};
    uint32_t renderer_vendor{}, renderer_device{};
    uint64_t physical_aperture{};
    bool worker{true}, overlay_visible{}, update_pending{};
    bool nvidia_paint_enabled{}, live_paint_enabled{};
    SerialOverlayRect overlay_rect{7, 8, 12, 11};
    uint8_t overlay_pixels[5 * 3 * 4]{};
    FbdevPresentUpdate update{};

    bool graphics_gpu_is_worker() { return worker; }
    void graphics_gpu_initialize(const FrameBufferConfig &) { assert(false); }
    void service_nvidia_display() { assert(false); }
    void schedule_nvidia_restart(uint64_t) { assert(false); }
    void service_vega_display() { assert(false); }
    void service_vega_restart(uint64_t) { assert(false); }
    static void intel_gen95_prepare_worker(void *) { assert(false); }
    size_t create_kernel_worker(void *entry, void *arg, const char *name)
    {
        assert(entry == (void *)intel_gen95_prepare_worker && arg == nullptr && name);
        if (!std::strcmp(name, "intel-gen95")) return ++startup_workers;
        assert(!std::strcmp(name, "intel-gen95-restart"));
        return ++restart_workers;
    }
    bool serial_overlay_set_target(const FrameBufferConfig *) { assert(false); return false; }
    bool fbdev_set_present_target(const FrameBufferConfig *) { assert(false); return false; }
    void graphics_perf_set_renderer(uint32_t vendor, uint32_t device)
    {
        renderer_vendor = vendor;
        renderer_device = device;
    }
    uint64_t virt_to_phys(uint64_t address)
    {
        assert(state.firmware && address == reinterpret_cast<uint64_t>(state.firmware->frame_buffer));
        return physical_aperture;
    }
    G2DStatus g2d_unregister_driver(void *context)
    {
        auto &slot = Skylake ? state.skylake : state.haswell;
        assert(context == &slot && slot.owner);
        return ::g2d_unregister_driver(slot.owner);
    }
    void write_serial_string(const char *message) { std::fputs(message, stderr); }
    void graphics_diagnostics_start() {}
    template <class... Args> void graphics_diagnostics_printf(const char *, Args...) {}
    void restart_acceleration(uint64_t) { assert(false && "Intel has no automatic runtime restart"); }
    uint64_t fbdev_present_generation() { return framebuffer_version; }
    uint64_t serial_overlay_present_generation() { return overlay_version; }
    bool graphics_permissions_active() { return false; }
    bool serial_overlay_present_frame(SerialOverlayFrame *frame)
    {
        if (!overlay_visible) return false;
        *frame = {overlay_rect, overlay_pixels, 5 * 4};
        return true;
    }
    bool fbdev_take_present_update(FbdevPresentUpdate *result)
    {
        if (!update_pending) return false;
        *result = update;
        update_pending = false;
        return true;
    }
    bool fbdev_take_present_regions(FbdevPresentRegions *result)
    {
        FbdevPresentUpdate current{};
        if (!fbdev_take_present_update(&current)) return false;
        *result = {current.generation, {}};
        if (current.exact || current.complete)
        {
            const auto &rect = current.damage;
            result->damage.add({int32_t(rect.x1), int32_t(rect.y1), rect.x2 - rect.x1, rect.y2 - rect.y1});
        }
        return true;
    }
    bool fbdev_take_present_damage(FbdevDamageRect *rect)
    {
        FbdevPresentUpdate current{};
        if (!fbdev_take_present_update(&current)) return false;
        *rect = current.damage;
        return true;
    }
    void refresh_part_sheet(void *sheet, int x1, int y1, int x2, int y2)
    {
        assert(sheet == this && !x1 && !y1);
        assert(uint32_t(x2) == state.mirror.horizontal_resolution && uint32_t(y2) == state.mirror.vertical_resolution);
        ++rebuild_requests;
    }
    void publish(FbdevDamageRect damage, bool exact, bool complete, bool advance = true)
    {
        if (advance) ++framebuffer_version;
        update = {damage, framebuffer_version, exact, complete};
        update_pending = true;
    }

#include "intel_runtime_production.inc"

    ~DisplayRuntime()
    {
        assert(!state.pending && !state.overlay_pending && !state.registered);
        g2d_surface_release(state.surface);
        g2d_surface_release(state.composed_surface);
        g2d_surface_release(state.overlay_surface);
        g2d_surface_release(state.overlay_output);
    }
};

template <class Backend, bool Skylake>
void runtime_scene_recovery(Device &device, Backend &backend, const G2DSurfaceDesc &display, const char *name)
{
    DisplayRuntime<Backend, Skylake> runtime;
    auto &state = runtime.state;
    if constexpr (Skylake)
        state.skylake.owner = &backend;
    else
        state.haswell.owner = &backend;
    state.pci = device.descriptor();
    // The extracted runtime compares its renderer identity to the slot.
    // Keep that comparison exact while the adapter forwards unregister.
    state.renderer = Skylake ? &state.skylake : &state.haswell;
    state.registered = state.selected = true;
    state.output = decltype(runtime)::Output::Accelerated;
    std::vector<uint8_t> mirror(display.stride_bytes * display.height, 0x22);
    const FrameBufferConfig firmware{device.firmware.data(), uint32_t(display.stride_bytes / 4), display.width,
                                      display.height, display.format == G2D_RGBA8888 ? kRGBR : kBGRR};
    state.firmware = &firmware;
    state.mirror = {mirror.data(), firmware.pixels_per_scan_line, display.width, display.height, firmware.pixel_format};
    G2DSurfaceDesc transfer = display;
    transfer.stride_bytes = uint64_t(display.width) * 4;
    assert(g2d_surface_create(&transfer, &state.surface) == G2D_OK);
    const G2DSurfaceDesc rgba{display.width, display.height, uint64_t(display.width) * 4,
                              G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> reference(rgba.stride_bytes * rgba.height, 0);
    G2DSurfaceView expected{rgba, reference.data(), reference.size(), G2D_ACCESS_READ_WRITE};
    const G2DSurfaceDesc bitmap_desc{17, 13, 80, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> bitmap(bitmap_desc.stride_bytes * bitmap_desc.height, 0x53);
    for (uint32_t y = 0; y < bitmap_desc.height; ++y)
        for (uint32_t x = 0; x < bitmap_desc.width; ++x)
        {
            auto *p = bitmap.data() + y * bitmap_desc.stride_bytes + x * 4;
            p[0] = uint8_t(x * 19 + 31);
            p[1] = uint8_t(y * 29 + 67);
            p[2] = uint8_t(x * 13 + y * 17);
            p[3] = uint8_t(x * 23 + y * 31);
        }
    const G2DSurfaceView source{bitmap_desc, bitmap.data(), bitmap.size(), G2D_ACCESS_READ};
    auto draw = [&](gpu::ManagedCompositor &compositor, G2DColor color) {
        const G2DRect full{0, 0, display.width, display.height};
        assert(compositor.fill(full, color) == G2D_OK);
        G2DOperation operation{G2D_OP_FILL, 0, &expected, nullptr, full, 0, 0, color, 0};
        assert(g2d_execute(&operation) == G2D_OK);
        for (uint32_t mode = 0; mode < 4; ++mode)
        {
            const G2DRect rect{0, 0, bitmap_desc.width, bitmap_desc.height};
            const int32_t x = 3 + mode * 17, y = 2 + mode * 6;
            assert(compositor.composite(x, y, source, rect, mode) == G2D_OK);
            operation = {G2D_OP_COMPOSITE, mode, &expected, &source, rect, x, y, {}, 0};
            assert(g2d_execute(&operation) == G2D_OK);
        }
    };
    auto compare_display = [&](std::vector<uint8_t> baseline, bool decorated = false) {
        G2DSurfaceView visible{display, baseline.data(), baseline.size(), G2D_ACCESS_WRITE};
        const G2DRect full{0, 0, display.width, display.height};
        assert(g2d_blit(&visible, 0, 0, &expected, &full, G2D_COPY_RGBA, 0) == G2D_OK);
        if (decorated)
        {
            const auto &panel = runtime.overlay_rect;
            const size_t row_bytes = size_t(panel.x2 - panel.x1) * 4;
            for (int y = panel.y1; y < panel.y2; ++y)
                std::memcpy(baseline.data() + y * display.stride_bytes + panel.x1 * 4,
                            runtime.overlay_pixels + (y - panel.y1) * row_bytes, row_bytes);
        }
        assert(device.visible_scanout() == baseline);
        return baseline;
    };
    auto service = [&] {
        Device::sleep(&device, 20000000);
        g2d_service();
        runtime.graphics_gpu_service(false);
    };

    // The same producer used by sheet composition hands off GPU-only pixels.
    runtime.cursor_handoff.allow(true);
    runtime.cursor_handoff.separate(true);
    gpu::FrameTime frame{};
    frame.request.add(gpu_now_ns(), true);
    frame.started_ns = gpu_now_ns();
    frame.width = display.width;
    frame.height = display.height;
    frame.full = true;
    runtime.graphics_gpu_frame_started(frame.started_ns);
    gpu::ManagedCompositor compositor;
    assert(runtime.graphics_gpu_composed_format() == display.format);
    assert(compositor.begin_gpu_async(display.width, display.height, runtime.graphics_gpu_composed_format()) == G2D_OK);
    draw(compositor, {73, 101, 179, 255});
    G2DSurface *scene{};
    G2DStatus finished = G2D_PENDING;
    for (unsigned i = 0; i < 256 && finished == G2D_PENDING; ++i)
    {
        finished = compositor.finish_gpu(&scene);
        if (finished == G2D_PENDING)
        {
            Device::sleep(&device, 1000000);
            g2d_service();
        }
    }
    assert(finished == G2D_OK && scene);
    G2DSurfaceDesc scene_desc{};
    assert(g2d_surface_describe(scene, &scene_desc) == G2D_OK && scene_desc.format == display.format);
    G2DSurfaceMap forbidden{};
    assert(g2d_cpu_begin(scene, G2D_ACCESS_READ, &forbidden) == G2D_BUSY);
    runtime.worker = false;
    assert(!runtime.graphics_gpu_composed_format());
    assert(runtime.graphics_gpu_present_composed(scene, nullptr, 0) == G2D_BAD_CONTEXT);
    runtime.worker = true;
    G2DSurfaceDesc incompatible = transfer;
    incompatible.format = display.format == G2D_RGBA8888 ? G2D_BGRA8888 : G2D_RGBA8888;
    G2DSurface *wrong_format{};
    assert(g2d_surface_create(&incompatible, &wrong_format) == G2D_OK);
    assert(runtime.graphics_gpu_present_composed(wrong_format, nullptr, 0) == G2D_UNSUPPORTED);
    assert(g2d_driver_capabilities() && state.output == decltype(runtime)::Output::Accelerated);
    g2d_surface_release(wrong_format);
    const auto padding_baseline = device.visible_scanout();
    for (size_t i = 0; i < sizeof(runtime.overlay_pixels); ++i)
        runtime.overlay_pixels[i] = uint8_t(23 + i * 13);
    runtime.overlay_visible = true;
    ++runtime.overlay_version;
    const uint64_t present_started = gpu_now_ns();
    G2DStatus submitted = runtime.graphics_gpu_present_composed(scene, nullptr, 0);
    assert(submitted == G2D_PENDING);
    for (unsigned i = 0; i < 32 && (submitted == G2D_PENDING || submitted == G2D_BUSY); ++i)
    {
        service();
        assert(device.visible_scanout() == padding_baseline && state.frames == 0);
        submitted = runtime.graphics_gpu_present_composed(scene, nullptr, 0);
    }
    assert(submitted == G2D_OK && state.frames == 1 && state.composed_surface == scene);
    const uint64_t present_completed = gpu_now_ns();
    assert(!runtime.cursor_handoff.visible());
    frame.ready_ns = gpu_now_ns();
    runtime.graphics_gpu_frame_ready(frame);
    assert(runtime.cursor_handoff.visible());
    gpu::FrameTime measured{};
    assert(runtime.frame_timing.pop(measured));
    assert(measured.direct_present && measured.gpu_completion && !measured.failed);
    assert(measured.ready_ns == measured.submitted_ns && measured.submitted_ns >= present_started);
    assert(measured.completed_ns >= measured.submitted_ns && measured.completed_ns <= present_completed);
    assert(!runtime.frame_timing.pop(measured));
    g2d_surface_release(scene);
    assert(compositor.stats().gpu_commands && !compositor.stats().cpu_commands);
    assert(compositor.close() == G2D_OK);
    const auto old_visible = compare_display(padding_baseline, true);
    assert(mirror != old_visible);
    service();
    assert(state.frames == 1 && !state.pending && !state.overlay_pending && device.visible_scanout() == old_visible);

    // Overlay composition queues a new scanout behind its GPU copy. Lose the
    // presentation acknowledgement while the previously displayed frame lives.
    runtime.overlay_pixels[0] ^= 0xff;
    ++runtime.overlay_version;
    device.refuse_flip = true;
    service();
    assert(state.pending);
    G2DSurfaceDesc overlay_desc{};
    assert(g2d_surface_describe(state.overlay_output, &overlay_desc) == G2D_OK && overlay_desc.format == display.format);
    G2DFenceInfo info{};
    for (unsigned i = 0; i < 32; ++i)
    {
        g2d_service();
        assert(g2d_fence_info(state.pending, &info) == G2D_OK);
        if (info.state == G2D_FENCE_QUIESCING) break;
        Device::sleep(&device, 20000000);
    }
    assert(info.state == G2D_FENCE_QUIESCING && !g2d_driver_capabilities());
    const auto pinned = device.memory.size();
    const auto table = device.table;
    const auto releases = device.releases;
    for (unsigned i = 0; i < 3; ++i)
    {
        service();
        assert(state.pending && !runtime.rebuild_requests && state.registered);
        assert(device.memory.size() == pinned && device.table == table && device.releases == releases);
        assert(device.visible_scanout() == old_visible && !state.cpu_rebuild_pending);
        assert(!backend.firmware_output_restored());
    }
    device.refuse_flip = false;
    for (unsigned i = 0; i < 32 && !state.cpu_rebuild_pending; ++i) service();
    assert(state.cpu_rebuild_pending && runtime.rebuild_requests == 1 && !state.cpu_visible);
    assert(!state.registered && !state.pending && !state.composed_surface && !state.overlay_pending);
    assert(state.output == decltype(runtime)::Output::FirmwareCpu);
    assert(device.memory.empty() && device.table == device.original && backend.firmware_output_restored());
    assert(!backend.firmware_output_preserved());
    // A fault cannot promise that old scanout pixels were checkpointed. The
    // restored firmware buffer must remain untouched until the fresh scene.
    const auto fallback_visible = device.visible_scanout();
    assert(fallback_visible != mirror);
    G2DDeviceStats stats{};
    assert(g2d_device_stats(&stats) == G2D_OK && !stats.downloads);

    // Delayed, partial, bounding-union and incomplete full-size publications
    // cannot turn the obsolete CPU mirror into an authoritative whole scene.
    const FbdevDamageRect full{0, 0, display.width, display.height};
    auto reject = [&](FbdevDamageRect damage, bool exact, bool complete, bool advance = true) {
        runtime.publish(damage, exact, complete, advance);
        service();
        assert(state.cpu_rebuild_pending && !state.cpu_visible && runtime.rebuild_requests == 1);
        assert(device.firmware == fallback_visible && !state.present_stats.full_copies && !state.present_stats.partial_copies);
    };
    reject(full, true, true, false);
    reject({1, 1, 3, 3}, true, false);
    reject(full, false, false);
    reject(full, true, false);
    reject(full, false, true);

    // Rebuild from fresh producer snapshots through the actual managed CPU
    // path. The fixture models the sheet worker's complete fbdev publication,
    // not execution of sheet.cpp, input scheduling or physical hardware.
    assert(compositor.begin(display.width, display.height) == G2D_OK);
    draw(compositor, {149, 37, 211, 255});
    auto canvas = runtime.mirror_view();
    canvas.access = G2D_ACCESS_READ_WRITE;
    assert(compositor.finish(canvas, {0, 0, display.width, display.height}) == G2D_OK);
    assert(compositor.stats().cpu_commands && compositor.close() == G2D_OK);
    service();
    assert(state.cpu_rebuild_pending && device.firmware == fallback_visible);
    runtime.publish(full, true, true);
    service();
    assert(!state.cpu_rebuild_pending && state.cpu_visible && state.present_stats.full_copies == 1);
    auto rebuilt = compare_display(fallback_visible, true);
    assert(rebuilt != old_visible);
    const auto copies = state.present_stats.full_copies;
    for (unsigned i = 0; i < 3; ++i) service();
    assert(state.present_stats.full_copies == copies && !state.present_stats.partial_copies);

    // Ordinary small updates resume as bounded firmware copies after the one
    // complete recovery frame. Row padding remains outside every publication.
    const G2DRect patch{1, 1, 3, 2};
    const G2DColor color{17, 227, 93, 255};
    G2DOperation operation{G2D_OP_FILL, 0, &canvas, nullptr, patch, 0, 0, color, 0};
    assert(g2d_execute(&operation) == G2D_OK);
    operation.dst = &expected;
    assert(g2d_execute(&operation) == G2D_OK);
    runtime.publish({1, 1, 4, 3}, true, false);
    service();
    assert(state.present_stats.full_copies == copies && state.present_stats.partial_copies == 1);
    compare_display(rebuilt, true);
    runtime.overlay_visible = false;
    service();
    compare_display(rebuilt);
    assert(state.present_stats.full_copies == copies + 1);
    assert(g2d_device_stats(&stats) == G2D_OK && !stats.downloads);
    std::fprintf(stderr, "Intel runtime scene-loss: backend=%s format=%u pinned_retries=3 "
                         "rebuild_requests=1 rejected_publications=5 stale_mirror_presents=0 "
                         "recovery_full_copies=1 later_partial_copies=1 downloads=0 "
                         "pixel_mismatches=0 padding_checked=1 format_matched=1 decorated_direct_presents=1\n",
                 name, display.format);
}

template <class Backend>
void healthy_restart(Device &device, Backend &backend, const G2DSurfaceDesc &display, uint64_t aperture,
                       const char *name)
{
    // Repeating a completed stop retains its result; a new acquisition must
    // revoke it until its own healthy shutdown has safely restored the output.
    assert(backend.stop() == G2D_OK && backend.firmware_output_restored());
    auto io = device.io();
    assert(backend.initialize(device.descriptor(), &io) == G2D_OK);
    assert(!backend.firmware_output_restored() && !backend.firmware_output_preserved());
    assert(backend.install() == G2D_OK);
    assert(backend.configure_display(display, aperture) == G2D_OK && backend.install_display() == G2D_OK);
    auto desc = display;
    desc.stride_bytes = uint64_t(desc.width) * 4;
    G2DSurface *surface{};
    assert(g2d_surface_create(&desc, &surface) == G2D_OK);
    const G2DColor color{41, 179, 97, 255};
    const G2DCommand command{sizeof(G2DCommand), G2D_OP_FILL, 0, surface, nullptr,
                             {0, 0, desc.width, desc.height}, 0, 0, color, 0};
    G2DFence *fence{};
    assert(g2d_submit_device_frame(&command, 1, nullptr, 0, &fence) == G2D_OK);
    assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
    G2DFenceInfo info{};
    assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == 1 && !info.cpu_commands);
    g2d_fence_release(fence);
    assert(g2d_present_surface(surface) == G2D_OK);
    const auto visible = device.visible_scanout();
    for (uint32_t y = 0; y < desc.height; ++y)
        for (uint32_t x = 0; x < desc.width; ++x)
        {
            const auto *p = visible.data() + y * display.stride_bytes + x * 4;
            assert(p[0] == (desc.format == G2D_RGBA8888 ? color.r : color.b));
            assert(p[1] == color.g && p[2] == (desc.format == G2D_RGBA8888 ? color.b : color.r));
        }
    G2DDeviceStats stats{};
    assert(g2d_device_stats(&stats) == G2D_OK && !stats.downloads);
    g2d_surface_release(surface);
    assert(g2d_unregister_driver(&backend) == G2D_OK);
    assert(backend.firmware_output_restored() && backend.firmware_output_preserved());
    assert(device.visible_scanout() == visible && device.memory.empty() && device.table == device.original);
    assert(backend.stop() == G2D_OK && backend.firmware_output_restored());
    std::fprintf(stderr, "Intel runtime healthy-restart: backend=%s format=%u flag_revoked=1 "
                         "healthy_frame_preserved=1 stop_idempotent=1 downloads=0\n", name, display.format);
}
#if XJ380_RUNTIME_SKYLAKE
#include "intel_gen95_prepare.inc"

enum class RegistrationTimeout { None, StartupDisplay, RestartDriver };
enum class Gen95Output { Scanout, Gop, ScanoutMemoryPressure, ExternalGop };
enum class Gen95Arena { Default, FirmwarePte, GopInPreferredRange, CompactHole };

void gen95_runtime_display(Gen95Output output, RegistrationTimeout timeout = RegistrationTimeout::None,
                           bool legacy = false, Gen95Arena arena = Gen95Arena::Default)
{
    Device device;
    device.registers[0x229c] = 0;
    constexpr Gen95Board board{0x5917, 7, 0x02800000, {0xff000000, 0, 0},
                                168, 0x80000088, 0x02000105, 0x4010, 0x40};
    const auto pci = device.set_gen95(board);
    auto io = device.io();
    const bool gop = output != Gen95Output::Scanout;
    const bool external = output == Gen95Output::ExternalGop;
    const G2DSurfaceDesc display{83, 37, 384, gop ? G2D_BGRA8888 : G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const bool gop_in_preferred = arena == Gen95Arena::GopInPreferredRange;
    const uint32_t gop_offset = gop_in_preferred ? kFirst * 4096 : 8U * 1024 * 1024;
    const auto local = device.firmware_display(display.width, display.height, display.stride_bytes, display.format,
                                              0, gop_offset);
    const auto aperture = external ? 0xc0000000ULL : local;
    constexpr uint32_t firmware_page = kFirst + 1;
    constexpr uint32_t late_firmware_page = firmware_page + kPages;
    constexpr uint32_t compact_first = kFirst + 64, compact_pages = 64U * 1024 * 1024 / 4096;
    if (arena == Gen95Arena::FirmwarePte)
        device.table[firmware_page] = device.original[firmware_page] = 0x33000001;
    if (arena == Gen95Arena::CompactHole)
    {
        for (uint32_t page = 1; page < kFirst; ++page)
            if (!(device.table[page] & 1)) device.table[page] = 0x33000001;
        std::fill(device.table.begin() + kFirst, device.table.begin() + compact_first, 0x33000001);
        std::fill(device.table.begin() + compact_first + compact_pages, device.table.end(), 0x33000001);
        device.original = device.table;
    }
    if (output == Gen95Output::Gop) device.registers[0x70280] = 1U << 31; // Another active plane retains GOP output.
    if (output == Gen95Output::ScanoutMemoryPressure)
    {
        // Allow one allocation of the firmware stride times height plus the
        // private scanout's 136 tail pages. Reject the second one.
        const uint64_t frame_bytes = display.stride_bytes * display.height;
        device.scanout_dma_bytes = ((frame_bytes + 4095) & ~4095ULL) + 136 * 4096;
    }

    gpu::SkylakeBackend backend;
    DisplayRuntime<gpu::SkylakeBackend, true> runtime;
    auto &state = runtime.state;
    using Output = decltype(runtime)::Output;
    using RestartMode = decltype(runtime)::DisplayState::RestartMode;
    using Stage = Gen95Stage;
    state.skylake.owner = &backend;
    legacy |= timeout == RegistrationTimeout::StartupDisplay;
    state.skylake.legacy_display = legacy;
    state.renderer = &state.skylake;
    state.pci = pci;
    state.selected = true;
    state.output = Output::FirmwareCpu;
    std::vector<uint8_t> mirror(display.stride_bytes * display.height, 0x49);
    const FrameBufferConfig firmware{device.firmware.data(), uint32_t(display.stride_bytes / 4), display.width,
                                      display.height, gop ? kBGRR : kRGBR};
    state.firmware = &firmware;
    state.mirror = {mirror.data(), firmware.pixels_per_scan_line, display.width, display.height, firmware.pixel_format};
    runtime.physical_aperture = aperture;
    auto desc = display;
    desc.stride_bytes = uint64_t(desc.width) * 4;
    assert(g2d_surface_create(&desc, &state.surface) == G2D_OK);
    const FbdevDamageRect full{0, 0, display.width, display.height};
    const auto service = [&] {
        Device::sleep(&device, 20000000);
        g2d_service();
        runtime.graphics_gpu_service(false);
    };

    runtime.start_intel_gen95_preparation(true);
    assert(runtime.startup_workers == 1 && state.gen95.stage == Stage::Preparing && state.gen95.startup);
    runtime.publish(full, true, true);
    service();
    auto initial_frame = device.visible_scanout();
    assert(state.output == Output::FirmwareCpu && state.cpu_visible && !state.registered &&
           !state.skylake.registrations && !g2d_driver_capabilities() && device.memory.empty());
    assert(std::memcmp(initial_frame.data(), mirror.data(), desc.width * 4) == 0);

    const G2DSurfaceView gop_view{display, firmware.frame_buffer, device.firmware.size(), G2D_ACCESS_WRITE};
    auto prepare = [&](bool startup, const std::vector<uint8_t> &visible) {
        const auto rejected = device.scanout_dma_rejections;
        const auto result = prepare_intel_gen95(backend, pci, gop_view, aperture, startup, state.gen95.scanout,
                                                state.gen95.firmware_binding, &io);
        if (output == Gen95Output::ScanoutMemoryPressure)
        {
            assert(device.scanout_dma_rejections == rejected + 1);
            assert(std::none_of(device.memory.begin(), device.memory.end(), [&](const auto &entry) {
                return entry.second.bytes == device.scanout_dma_bytes;
            }));
        }
        assert(result == G2D_OK && state.gen95.scanout == !gop && device.visible_scanout() == visible);
        assert(backend.firmware_device_copy() == (gop && !external) && !g2d_driver_capabilities());
        assert(state.gen95.firmware_binding.captured() == !external);
        uint32_t expected_arena = kFirst;
        if (arena == Gen95Arena::FirmwarePte) expected_arena = (startup ? firmware_page : late_firmware_page) + 1;
        if (arena == Gen95Arena::GopInPreferredRange) expected_arena += uint32_t((device.firmware.size() + 4095) / 4096);
        if (arena == Gen95Arena::CompactHole) expected_arena = compact_first;
        assert(device.registers[kStart] == expected_arena * 4096);
        return result;
    };
    const auto prepared = prepare(true, initial_frame);
    __atomic_store_n(&state.gen95.status, int32_t(prepared), __ATOMIC_RELEASE);
    const uint64_t boot_now = gpu_now_ns();
    state.skylake.block_registration = true;
    runtime.service_intel_gen95_display(boot_now);
    assert(state.gen95.stage == Stage::Registering && state.output == Output::FirmwareCpu &&
           !state.registered && !state.skylake.displays && !runtime.live_paint_enabled);
    state.skylake.block_registration = false;
    state.skylake.block_display = true;
    runtime.service_intel_gen95_display(boot_now + 1);
    if (legacy)
        assert(state.gen95.stage == Stage::Registering && state.output == Output::FirmwareCpu && state.registered &&
               state.skylake.registrations == 2 && state.skylake.displays == 1 && !runtime.live_paint_enabled);
    if (timeout == RegistrationTimeout::StartupDisplay)
    {
        // The native scanout callback could not be registered. Only retire
        // the tested channels once a full display admission budget expires.
        assert(!gop);
        runtime.service_intel_gen95_display(boot_now + 1 + G2D_DEVICE_TIMEOUT_NS);
        assert(state.gen95.stage == Stage::Inactive && state.renderer_stopped && !state.registered &&
               state.output == Output::FirmwareCpu && !g2d_driver_capabilities() &&
               device.memory.empty() && backend.firmware_output_restored());
        return;
    }
    if (legacy)
    {
        state.skylake.block_display = false;
        runtime.service_intel_gen95_display(boot_now + 2);
    }
    assert(state.gen95.stage == Stage::Inactive && state.output == Output::Accelerated && state.registered &&
           state.skylake.registrations == 2 && state.skylake.displays == (legacy ? 2U : 0U) &&
           runtime.rebuild_requests == 1 && (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS) &&
           runtime.live_paint_enabled && runtime.cursor_handoff.allowed() == !gop &&
           state.restart_mode == RestartMode::IntelGen95 && device.visible_scanout() == initial_frame);
    assert(runtime.renderer_vendor == pci.vendor && runtime.renderer_device == pci.device);
    assert(backend.firmware_device_copy() == (gop && !external) && g2d_driver_capabilities() & G2D_CAP_COMPOSITE);
    state.skylake.registrations = state.skylake.displays = runtime.rebuild_requests = 0;
    const auto old_cursor_epoch = runtime.cursor_handoff.software_epoch();
    runtime.cursor_handoff.separate(!gop);

    if (arena == Gen95Arena::FirmwarePte)
    {
        // A page at the end of the selected range was never used by either
        // queue. Preserve this new firmware entry when stopping the renderer.
        assert(device.table[late_firmware_page] == device.original[late_firmware_page] &&
               !(device.table[late_firmware_page] & 1));
        device.table[late_firmware_page] = device.original[late_firmware_page] = 0x33100001;
    }
    const uint32_t first_page = uint32_t((local - pci.bars[2].address) / 4096);
    const bool changed_at_stop = output == Gen95Output::ScanoutMemoryPressure;
    if (changed_at_stop) device.table[first_page] ^= 1ULL << 32;
    runtime.begin_recovery();
    assert(state.output == Output::FirmwareCpu && state.renderer_stopped && !state.registered &&
           backend.firmware_output_restored() == !changed_at_stop && !g2d_driver_capabilities() && device.memory.empty());
    if (arena == Gen95Arena::FirmwarePte)
        assert(device.table[firmware_page] == 0x33000001 && device.table[late_firmware_page] == 0x33100001);
    assert(runtime.cursor_handoff.software_epoch() != old_cursor_epoch && !runtime.cursor_handoff.software_retired());
    state.cpu_rebuild_pending = true;
    state.cpu_rebuild_generation = runtime.framebuffer_version;
    runtime.publish(full, true, false);
    service();
    assert(!state.cpu_visible && !runtime.restart_workers && !state.retry_after);
    const bool change_binding = timeout == RegistrationTimeout::None && !legacy && !external;
    const auto old_firmware = device.firmware;
    if (change_binding)
    {
        // Also cover a PTE lost only after stop succeeded, before software
        // output publishes any pixels to the restored firmware plane.
        if (!changed_at_stop) device.table[first_page] ^= 1ULL << 32;
        mirror[4] ^= 0x80;
        runtime.publish(full, true, true);
        service();
        assert(device.firmware == old_firmware && !state.cpu_visible && !runtime.restart_workers);
        // A second write while the binding is unavailable replaces the saved
        // damage record. Both pixels must appear after the binding returns.
        mirror[36 * display.stride_bytes + 78 * 4] ^= 0x40;
        runtime.publish({78, 36, 79, 37}, true, false);
        service();
        assert(device.firmware == old_firmware && !state.cpu_visible && !runtime.restart_workers);
        device.table[first_page] ^= 1ULL << 32;
    }
    else runtime.publish(full, true, true);
    service();
    assert(state.cpu_visible && !state.cpu_rebuild_pending && !runtime.restart_workers);
    if (change_binding)
    {
        assert(device.firmware[4] == mirror[4]);
        assert(device.firmware[36 * display.stride_bytes + 78 * 4] == mirror[36 * display.stride_bytes + 78 * 4]);
    }
    const auto software = device.visible_scanout();

    constexpr uint64_t now = 100000000;
    constexpr uint64_t delay = 2000000000ULL;
    runtime.cursor_handoff.acknowledge_software(old_cursor_epoch);
    runtime.service_intel_gen95_display(now);
    assert(!state.retry_after);
    runtime.cursor_handoff.separate(false);
    runtime.cursor_handoff.acknowledge_software(runtime.cursor_handoff.software_epoch());
    runtime.service_intel_gen95_display(now);
    runtime.service_intel_gen95_display(now + delay - 1);
    assert(state.retry_after == now + delay && !runtime.restart_workers);
    uint64_t retry_at = now + delay;
    if (change_binding)
    {
        // A relocated register BAR invalidates the old GGTT alias even
        // with identical PTE contents. Do not consume a restart attempt.
        device.pci[0x10 / 4] ^= 0x01000000;
        runtime.service_intel_gen95_display(retry_at);
        service();
        assert(!state.cpu_visible && !state.restart_attempts && !runtime.restart_workers);
        device.pci[0x10 / 4] ^= 0x01000000;
        service();
        assert(state.cpu_visible);
        runtime.service_intel_gen95_display(retry_at + 1);
        retry_at = state.retry_after;
        assert(retry_at && !state.restart_attempts && !runtime.restart_workers);
    }
    runtime.service_intel_gen95_display(retry_at);
    runtime.service_intel_gen95_display(retry_at + 1);
    assert(runtime.restart_workers == 1 && state.gen95.stage == Stage::Preparing && !state.renderer_stopped &&
           !state.registered && state.output == Output::FirmwareCpu);

    // The host scheduler adapter runs the exact private restart preparation.
    const auto result = prepare(false, software);
    __atomic_store_n(&state.gen95.status, int32_t(result), __ATOMIC_RELEASE);
    if (change_binding)
    {
        const auto last_page = first_page + uint32_t((device.firmware.size() - 1) / 4096);
        device.table[last_page] ^= 1ULL << 32;
        runtime.service_intel_gen95_display(retry_at + 1);
        assert(!state.cpu_visible && !state.skylake.registrations && !state.registered &&
               state.gen95.stage == Stage::Registering && state.restart_attempts == 1);
        device.table[last_page] ^= 1ULL << 32;
        device.clock = std::max(device.clock, retry_at + 1);
        service();
        assert(state.cpu_visible && !state.registered);
        retry_at = gpu_now_ns();
    }

    state.skylake.block_registration = true;
    runtime.service_intel_gen95_display(retry_at + 2);
    assert(!state.registered && !state.skylake.displays && !runtime.live_paint_enabled);
    if (timeout == RegistrationTimeout::RestartDriver)
    {
        runtime.service_intel_gen95_display(retry_at + 2 + G2D_DEVICE_TIMEOUT_NS);
        assert(state.gen95.stage == Stage::Inactive && state.renderer_stopped && !state.registered &&
               state.output == Output::FirmwareCpu && !g2d_driver_capabilities() &&
               device.memory.empty() && backend.firmware_output_restored());
        return;
    }
    state.skylake.block_registration = false;
    state.skylake.block_display = true;
    runtime.service_intel_gen95_display(retry_at + 3);
    if (legacy)
    {
        assert(state.registered && state.gen95.stage == Stage::Registering && state.output == Output::FirmwareCpu &&
               state.skylake.registrations == 2 && state.skylake.displays == 1 && !runtime.live_paint_enabled);
        state.skylake.block_display = false;
        runtime.service_intel_gen95_display(retry_at + 4);
    }
    assert(state.gen95.stage == Stage::Inactive && state.registered && state.output == Output::Accelerated &&
           state.skylake.registrations == 2 && state.skylake.displays == (legacy ? 2U : 0U) &&
           runtime.rebuild_requests == 1 && (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS) &&
           runtime.restart_workers == 1 && runtime.live_paint_enabled && runtime.cursor_handoff.allowed() == !gop &&
           device.visible_scanout() == software);
    assert(backend.firmware_device_copy() == (gop && !external) && g2d_driver_capabilities() & G2D_CAP_COMPOSITE);

    const G2DRect area{0, 0, desc.width, desc.height}, tile{0, 0, 9, 5};
    const G2DSurfaceDesc tiles{tile.width, tile.height, uint64_t(tile.width) * 4, desc.format, G2D_ALPHA_STRAIGHT};
    const G2DColor base{29, 141, 20, 255}, bitmap_color{201, 12, 160, 129};
    G2DSurface *scene{}, *bitmap{};
    assert(g2d_surface_create_device_target(&desc, &scene) == G2D_OK && g2d_surface_create(&tiles, &bitmap) == G2D_OK);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(bitmap, G2D_ACCESS_WRITE, &map) == G2D_OK);
    assert(g2d_fill_rect(&map.view, &tile, bitmap_color) == G2D_OK);
    assert(g2d_cpu_end(&map, &tile) == G2D_OK);
    const G2DCommand commands[] = {
        {sizeof(G2DCommand), G2D_OP_FILL, 0, scene, nullptr, area, 0, 0, base, 0},
        {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, scene, bitmap, tile, 7, 11, {}, 0},
        {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, scene, bitmap, tile, 29, 21, {}, 0},
    };
    G2DFence *fence{};
    assert(g2d_submit_device_frame(commands, 3, nullptr, 0, &fence) == G2D_OK);
    assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
    G2DFenceInfo evidence{};
    assert(g2d_fence_info(fence, &evidence) == G2D_OK && evidence.device_commands == 3 && !evidence.cpu_commands);
    assert(g2d_cpu_begin(scene, G2D_ACCESS_READ, &map) == G2D_BUSY);
    assert(runtime.graphics_gpu_present_composed(scene, nullptr, 0) == G2D_OK);

    auto expected = software;
    G2DSurfaceView reference{display, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    std::vector<uint8_t> bitmap_pixels(tiles.stride_bytes * tiles.height);
    G2DSurfaceView source{tiles, bitmap_pixels.data(), bitmap_pixels.size(), G2D_ACCESS_READ_WRITE};
    assert(g2d_fill_rect(&source, &tile, bitmap_color) == G2D_OK);
    assert(g2d_fill_rect(&reference, &area, base) == G2D_OK);
    assert(g2d_blit(&reference, 7, 11, &source, &tile, G2D_COPY_RGBA, 0) == G2D_OK);
    assert(g2d_composite(&reference, 29, 21, &source, &tile, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    assert(device.visible_scanout() == expected);
    g2d_fence_release(fence);
    if (output == Gen95Output::ScanoutMemoryPressure)
    {
        const G2DRect damage[] = {{1, 2, 3, 2}, {70, 30, 4, 3}};
        const G2DColor patch{241, 13, 96, 255};
        const G2DCommand fills[] = {
            {sizeof(G2DCommand), G2D_OP_FILL, 0, scene, nullptr, damage[0], 0, 0, patch, 0},
            {sizeof(G2DCommand), G2D_OP_FILL, 0, scene, nullptr, damage[1], 0, 0, patch, 0},
        };
        const auto allocated = device.allocations;
        assert(g2d_submit_device_frame(fills, 2, nullptr, 0, &fence) == G2D_OK);
        assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
        assert(g2d_fence_info(fence, &evidence) == G2D_OK && evidence.device_commands == 2 && !evidence.cpu_commands);
        g2d_fence_release(fence);
        const auto copies = device.copy_rects.size();
        const auto batches = device.fences;
        assert(runtime.graphics_gpu_present_composed(scene, damage, 2) == G2D_OK);
        assert(device.fences == batches + 1 && device.copy_rects.size() == copies + 2 &&
               device.allocations == allocated);
        for (const auto &rect : damage)
        {
            assert(std::any_of(device.copy_rects.begin() + copies, device.copy_rects.end(), [&](const G2DRect &copy) {
                return copy.x == rect.x && copy.y == rect.y && copy.width == rect.width && copy.height == rect.height;
            }));
            assert(g2d_fill_rect(&reference, &rect, patch) == G2D_OK);
        }
        assert(device.visible_scanout() == expected);
        std::puts("PASS Gen9.5 second-private-scanout allocation rejected at startup and restart, "
                  "both output regions copied in one BCS batch without a new DMA allocation");
    }
    G2DDeviceStats stats{};
    assert(g2d_device_stats(&stats) == G2D_OK && !stats.downloads);
    g2d_surface_release(bitmap);
    g2d_surface_release(scene);
    runtime.graphics_gpu_invalidate_composed_scene();
    runtime.begin_recovery();
    assert(state.output == Output::FirmwareCpu && !state.registered && device.memory.empty() &&
           device.table == device.original && backend.firmware_output_restored());
    std::printf("PASS Gen9.5 startup/restart mode=%s software_output_during_probe=1 fresh_cpu_frame=1 "
                "worker_count=1 native_commands=3 downloads=0 pixel_mismatches=0\n",
                external ? "external-gop" : gop ? "gop-bcs" : "scanout");
    if (change_binding)
        std::puts("PASS Gen9.5 GOP PTE and BAR changes defer CPU copies and GPU readmission until full redraw");
    if (arena == Gen95Arena::FirmwarePte)
        std::puts("PASS Gen9.5 occupied preferred GGTT and late firmware PTE: relocated on boot and restart");
    if (arena == Gen95Arena::GopInPreferredRange)
        std::puts(gop ? "PASS Gen9.5 GOP in old GGTT window: intact aperture and native BCS output" :
                        "PASS Gen9.5 GOP in old GGTT window: intact aperture and private scanout");
    if (arena == Gen95Arena::CompactHole)
        std::puts("PASS Gen9.5 selected a 64 MiB GGTT hole and kept native drawing and output");
}
#endif

} // namespace

int main()
{
    for (const auto format : {G2D_RGBA8888, G2D_BGRA8888})
    {
#if XJ380_RUNTIME_SKYLAKE
        Device device;
        device.registers[0x229c] = 0;
        gpu::SkylakeBackend backend;
        const char *name = "skylake";
#else
        Device device(1, true);
        gpu::HaswellBackend backend;
        const char *name = "haswell";
#endif
        const auto aperture = device.firmware_display(83, 37, 384, format);
        auto io = device.io();
        const G2DSurfaceDesc display{83, 37, 384, format, G2D_ALPHA_STRAIGHT};
        assert(backend.initialize(device.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
        assert(backend.configure_display(display, aperture) == G2D_OK && backend.install_display() == G2D_OK);
        runtime_scene_recovery<decltype(backend), bool(XJ380_RUNTIME_SKYLAKE)>(device, backend, display, name);
        healthy_restart(device, backend, display, aperture, name);
        assert(g2d_trim_device_cache() == G2D_OK && device.memory.empty() && device.table == device.original);
    }
#if XJ380_RUNTIME_SKYLAKE
    gen95_runtime_display(Gen95Output::Scanout);
    gen95_runtime_display(Gen95Output::Gop);
    gen95_runtime_display(Gen95Output::ScanoutMemoryPressure);
    gen95_runtime_display(Gen95Output::ExternalGop);
    gen95_runtime_display(Gen95Output::Gop, RegistrationTimeout::None, true);
    gen95_runtime_display(Gen95Output::Scanout, RegistrationTimeout::StartupDisplay);
    gen95_runtime_display(Gen95Output::Scanout, RegistrationTimeout::RestartDriver);
    gen95_runtime_display(Gen95Output::Scanout, RegistrationTimeout::None, false, Gen95Arena::FirmwarePte);
    gen95_runtime_display(Gen95Output::Scanout, RegistrationTimeout::None, false, Gen95Arena::GopInPreferredRange);
    gen95_runtime_display(Gen95Output::Gop, RegistrationTimeout::None, false, Gen95Arena::GopInPreferredRange);
    gen95_runtime_display(Gen95Output::Scanout, RegistrationTimeout::None, false, Gen95Arena::CompactHole);
#endif
    std::puts("PASS Intel production display worker waits for a complete rebuilt scene after GPU presentation loss");
}
