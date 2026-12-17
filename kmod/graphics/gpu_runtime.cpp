#include <fbdev.h>
#include <fs/vfs/vfs.h>
#include <graphics/accel2d_damage.h>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_device_frame.h>
#include <graphics/diagnostic_log.h>
#include <graphics/gpu_runtime.h>
#include <graphics/permissions.h>
#include <graphics/perf.h>
#include <graphics/sheet.h>
#include <mm/hhdm.h>
#include <serial_overlay.h>
#include <task/kernel_worker.h>

#include <amd/probe.h>
#include <amd/vega10_backend.h>
#include <cursor_handoff.h>
#include <display_patch.h>
#include <intel/intel_backend.h>
#include <intel/intel_gen95.h>
#include <intel/intel_skylake_backend.h>
#include <nvidia/copy_backend.h>
#include <nvidia/probe.h>
#include <svga/vmware_backend.h>
#include <virtio/virgl_backend.h>

extern SHEET_INFO *sht_img;

namespace {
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

enum class NvidiaStage
{
    Inactive,
    Starting,
    Restarting,
    Registering
};

enum class Gen95Stage
{
    Inactive,
    Preparing,
    Registering
};

struct DisplayState
{
    enum class RestartMode
    {
        Disabled,
        StartupDisplayQuery,
        Runtime,
        IntelGen95
    };

    const FrameBufferConfig *firmware{};
    FrameBufferConfig        mirror{};
    GpuPciDevice             pci{};
    gpu::VirglBackend        virgl;
    gpu::VmwareBackend       vmware;
    gpu::HaswellBackend      haswell;
    gpu::SkylakeBackend      skylake;
    gpu::VirtioGpu           virtio_cpu;
    gpu::VmwareSvga          vmware_cpu;
    GraphicsGpuPresentStats   present_stats{};
    gpu::VirtioResource     *cpu_scanout{};
    G2DSurface              *surface{};
    G2DFence                *pending{};
    // finish_gpu transfers its completed canvas. Retain that authority until
    // replacement; the legacy CPU mirror can still contain an older frame.
    G2DSurface              *composed_surface{}, *overlay_surface{}, *overlay_output{};
    G2DSurface              *composed_patch_surfaces[G2D_DISPLAY_MAX_REGIONS]{};
    G2DFence                *overlay_pending{}, *pending_overlay_merge{};
    G2DDamage                composed_damage{};
    uint64_t                 composed_damage_generation{}, overlay_framebuffer_generation{}, overlay_present_generation{};
    bool                     composed_resync_requested{}, overlay_output_pending{};
    bool                     composed_present_waiting{}, retain_overlay_merge{};
    bool                     composed_update_active{}, composed_full_active{};
    uint64_t                 composed_full_generation{};
    bool                     overlay_output_valid{};
    bool                     overlay_partial_announced{};
    // A panel merge can fail before it writes the scene. Reuse the patches
    // from that submission while the display worker still owns their staging
    // surfaces, so new framebuffer writes keep their own generation.
    struct
    {
        G2DCommand commands[G2D_DISPLAY_MAX_REGIONS]{};
        uint64_t   previous_generation{};
        uint32_t   count{};
        ScenePatchRetry phase{};
    } scene_patch_retry;
    // Keep the clean scene and accepted display work separate until scanout
    // confirms the current composition.
    struct
    {
        G2DFence *merge{}, *present{};
        uint64_t  framebuffer_generation{}, overlay_generation{};
        uint64_t  submitted_ns{}, partial_pixels_before{};
        GraphicsPerfStamp performance{};
        bool      ready{}, queued_with_panel{};
    } direct_output;
    // A lost GPU-only scene has no complete CPU checkpoint. Do not expose the
    // old transfer mirror while the sheet worker rebuilds an entire CPU frame.
    bool                     cpu_rebuild_pending{};
    uint64_t                 cpu_rebuild_generation{};
    GraphicsPerfStamp        pending_performance{};
    // The GPU-only present completes before sheet's frame-ready callback.
    // Bind its acknowledgement to this composition, not a reusable fbdev generation.
    struct
    {
        uint64_t started_ns{}, submitted_ns{}, completed_ns{}, generation{};
        bool active{}, presented{};
    } direct_frame;
    void                    *renderer{};
    Output                   output{Output::None};
    RestartMode              restart_mode{RestartMode::Disabled};
    uint64_t                 framebuffer_generation{}, overlay_generation{}, last_attempt{}, frames{}, retry_after{};
    uint32_t                 restart_attempts{};
    bool                     registered{}, selected{}, announced{}, renderer_stopped{}, cpu_bound{}, cpu_visible{};
    bool                     restart_wait_logged{}, restored_frame_pending{};
    bool                     accelerated_copy_valid{};
    bool                     composed_announced{};
    NvidiaStage              nvidia_stage{};
    uint64_t                 nvidia_registration_started{};
    bool                     nvidia_has_scanout{};
    bool                     vega_display_pending{}, vega_restart_pending{};
    uint64_t                 vega_registration_started{};
    struct
    {
        Gen95Stage stage{};
        int32_t    status{G2D_PENDING};
        uint64_t   registration_started{};
        bool       startup{}, scanout{}, firmware_binding_ready{};
        gpu::SkylakeFirmwareBinding firmware_binding;
    } gen95;
    // Only the input owner accesses these flags; the display worker uses the
    // atomic handoff below, never the input state or its snapshot storage.
    bool                     cursor_separated{}, cursor_failed{}, cursor_announced{};
};
// Backend callbacks, native handles and mirrors are boot-lived. A completed
// canvas uses a retained reference; accepted queue work owns its references
// independently of application exits and observation timeouts.
DisplayState state;
bool nvidia_paint_enabled;
bool live_paint_enabled;
gpu::CursorHandoff cursor_handoff;
gpu::FrameTimingTracker frame_timing;

void announce_restored_frame()
{
    if (!state.restored_frame_pending) return;
    state.restored_frame_pending = false;
    write_serial_fmt("gpu desktop: acceleration restored frame visible attempt=%u\n", state.restart_attempts);
}

void log_frame_complete(uint64_t now, G2DStatus status, bool gpu_completion)
{
    gpu::FrameTime sample{};
    if (!frame_timing.complete(now, status == G2D_OK, sample)) return;
    sample.status = sample.failed && status == G2D_OK ? int(G2D_CANCELLED) : int(status);
    sample.gpu_completion = gpu_completion;
    // Printing changes the visible debug overlay. Keep completion records in
    // memory until sampling has stopped and large-frame activity is idle.
    static uint64_t large_samples;
    if (sample.full || !(large_samples++ & 3U)) frame_timing.record(sample);
}

void report_frame_timing()
{
    static uint64_t last_report;
    const uint64_t now = gpu_now_ns();
    if (last_report && now >= last_report && now - last_report < 100000000ULL) return;
    last_report = now;
    const auto us = [](uint64_t first, uint64_t last) {
        return (unsigned long long)(gpu::FrameTimingTracker::elapsed(first, last) / 1000);
    };
    const uint64_t dropped = frame_timing.take_dropped();
    if (dropped) graphics_diagnostics_printf("FRAME_TIME_DROPPED count=%llu\n", (unsigned long long)dropped);
    gpu::FrameTime sample{};
    for (unsigned i = 0; i < 2 && frame_timing.pop(sample); ++i)
        graphics_diagnostics_printf("FRAME_TIME id=%llu kind=%s size=%ux%u requests=%llu full_requests=%llu coalesced=%llu "
                         "queue_us=%llu queue_latest_us=%llu compose_publish_us=%llu ready_to_submit_us=%llu "
                         "present_observed_us=%llu total_us=%llu full_total_us=%llu done_ns=%llu "
                         "status=%d endpoint=%s\n",
                         (unsigned long long)sample.id, sample.full ? "full" : "large", sample.width, sample.height,
                         (unsigned long long)sample.request.requests, (unsigned long long)sample.request.full_requests,
                         (unsigned long long)sample.coalesced, us(sample.request.first_ns, sample.started_ns),
                         us(sample.request.last_ns, sample.started_ns), us(sample.started_ns, sample.ready_ns),
                         us(sample.ready_ns, sample.submitted_ns), us(sample.submitted_ns, sample.completed_ns),
                         us(sample.request.first_ns, sample.completed_ns),
                         sample.full ? us(sample.request.full_requests ? sample.request.full_ns : sample.request.first_ns,
                                           sample.completed_ns) : 0,
                         (unsigned long long)sample.completed_ns, sample.status,
                         sample.direct_present ? "gpu-present-complete" :
                         sample.gpu_completion ? "gpu-fence-observed" : "cpu-copy-complete");
    const uint64_t native_dropped = state.skylake.dropped_traces();
    if (native_dropped) graphics_diagnostics_printf("INTEL_BATCH_DROPPED count=%llu\n", (unsigned long long)native_dropped);
    gpu::IntelBatchTime native{};
    for (unsigned i = 0; i < 2 && state.skylake.take_trace(native); ++i)
        graphics_diagnostics_printf("INTEL_BATCH gen=%llu seq=%llu ops=%u words=%u accepted_ns=%llu done_ns=%llu "
                         "prepare_us=%llu first_poll_delay_us=%llu completion_observed_us=%llu polls=%u status=%d "
                         "core_seq=%llu group=%u groups=%u pixels=%llu\n",
                         (unsigned long long)native.generation, (unsigned long long)native.sequence,
                         native.operations, native.words, (unsigned long long)native.accepted_ns,
                         (unsigned long long)native.done_ns, us(native.began_ns, native.accepted_ns),
                         us(native.accepted_ns, native.first_poll_ns), us(native.accepted_ns, native.done_ns),
                         native.polls, int(native.status), (unsigned long long)native.core_sequence,
                         native.group, native.groups, (unsigned long long)native.pixels);
}

struct IntelStartup
{
    G2DStatus status;
    bool      registered, firmware_display;
};

template <class Backend>
IntelStartup initialize_intel_output(Backend &backend, const G2DSurfaceDesc &desc, uint64_t physical,
                                      const char *phase, G2DStatus initialized)
{
    const auto step = [](const char *name, G2DStatus status) {
        write_serial_fmt("gpu desktop: init step=%s status=%d\n", name, int(status));
        return status;
    };
    IntelStartup result{step(phase, initialized), false, false};
    if (result.status != G2D_OK) return result;
    result.status = step("display-configure", backend.configure_display(desc, physical));
    // UNSUPPORTED rejects the firmware layout without taking display ownership.
    // A healthy private renderer can still serve managed drawing and readback.
    // Faults, failed allocations and unacknowledged work cannot use this route.
    if (result.status != G2D_OK && result.status != G2D_UNSUPPORTED) return result;
    result.firmware_display = result.status == G2D_UNSUPPORTED;
    result.status          = step("driver-register", backend.install());
    result.registered      = result.status == G2D_OK;
    if (!result.registered) return result;
    if (result.firmware_display)
        write_serial_string("gpu desktop: renderer active; firmware display retained\n");
    else
        result.status = step("display-register", backend.install_display());
    return result;
}

enum class BackendPolicy
{
    Auto,
    Cpu,
    IntelGen95,
    NvidiaGsp,
    NvidiaOpen,
    AmdGfx9Probe,
    AmdVegaMec,
    AmdVega10
};

BackendPolicy configured_backend()
{
    auto *file = vfs_open("/config/graphics/backend.conf");
    if (!file)
    {
        write_serial_string("gpu desktop: backend policy=auto source=missing-config\n");
        return BackendPolicy::Auto;
    }
    char           value[16]{};
    const uint64_t size  = file->size;
    const size_t   count = size < sizeof(value) ? vfs_read(file, value, 0, size) : 0;
    vfs_close(file);
    if (count != size || !count || size >= sizeof(value))
    {
        write_serial_fmt("gpu desktop: backend policy=rejected size=%llu read=%llu\n", size, uint64_t(count));
        return BackendPolicy::Cpu;
    }
    size_t end = count;
    while (end && (value[end - 1] == '\n' || value[end - 1] == '\r' || value[end - 1] == ' '))
        --end;
    const struct Choice
    {
        const char *name;
        size_t bytes;
        BackendPolicy policy;
    } choices[]{{"auto", 4, BackendPolicy::Auto}, {"cpu", 3, BackendPolicy::Cpu},
                 {"intel-gen95", 11, BackendPolicy::IntelGen95},
                 {"nvidia-gsp", 10, BackendPolicy::NvidiaGsp}, {"nvidia-open", 11, BackendPolicy::NvidiaOpen},
                 {"vega10-probe", 12, BackendPolicy::AmdGfx9Probe},
                 {"vega10-mec", 10, BackendPolicy::AmdVegaMec}, {"vega10", 6, BackendPolicy::AmdVega10}};
    for (const auto &choice : choices)
    {
        if (end != choice.bytes || memcmp(value, choice.name, end)) continue;
        write_serial_fmt("gpu desktop: backend policy=%s source=config\n", choice.name);
        return choice.policy;
    }
    write_serial_string("gpu desktop: backend policy=invalid source=config\n");
    return BackendPolicy::Cpu;
}

bool select_intel_gen95(GpuPciDevice &selected)
{
    GpuPciDevice match{}, candidate{};
    G2DStatus status;
    for (uint32_t index = 0; (status = gpu_pci_device(index, &candidate)) == G2D_OK; ++index)
    {
        if (gpu::intel_gen95(candidate) == gpu::IntelGen95::None) continue;
        if (match.cookie)
        {
            write_serial_string("gpu desktop: selection skipped reason=multiple-intel-gen95-devices\n");
            return false;
        }
        match = candidate;
    }
    if (status != G2D_INVALID)
    {
        write_serial_fmt("gpu desktop: selection skipped reason=intel-gen95-enumeration status=%d\n", int(status));
        return false;
    }
    if (!match.cookie)
    {
        write_serial_string("gpu desktop: selection skipped reason=no-intel-gen95-device\n");
        return false;
    }
    selected = match;
    write_serial_fmt("gpu desktop: gen95 selected pci=%04x:%02x:%02x.%x id=%04x:%04x\n",
                     match.segment, match.bus, match.slot, match.function, match.vendor, match.device);
    return true;
}

G2DSurfaceView mirror_view()
{
    G2DSurfaceView       view{};
    const auto          &fbc = state.mirror;
    const G2DSurfaceDesc desc{fbc.horizontal_resolution, fbc.vertical_resolution,
                              uint64_t(fbc.pixels_per_scan_line) * 4,
                              fbc.pixel_format == PixelFormat::kRGBR ? G2D_RGBA8888 : G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    g2d_surface_wrap(&view, &desc, fbc.frame_buffer, desc.stride_bytes * desc.height, G2D_ACCESS_READ);
    return view;
}

bool prepare_display_mirror(const FrameBufferConfig &framebuffer, uint64_t bytes)
{
    state.firmware            = &framebuffer;
    state.mirror              = framebuffer;
    state.mirror.frame_buffer = static_cast<uint8_t *>(malloc(bytes));
    if (!state.mirror.frame_buffer)
    {
        write_serial_fmt("gpu desktop: selection failed reason=mirror-allocation bytes=%llu\n", bytes);
        return false;
    }
    memcpy(state.mirror.frame_buffer, framebuffer.frame_buffer, bytes);
    G2DSurfaceDesc desc = mirror_view().desc;
    desc.stride_bytes   = uint64_t(desc.width) * 4;
    G2DStatus result    = g2d_surface_create(&desc, &state.surface);
    if (result != G2D_OK)
    {
        write_serial_fmt("gpu desktop: selection failed reason=surface-create status=%d\n", int(result));
        return false;
    }
    // Prepare all legacy display producers BEFORE a device reset invalidates GOP.
    // Storage is deliberately never freed: a concurrent fbdev writer may have
    // captured the previous target, matching its existing nonatomic copy semantics.
    SerialOverlayRect old_panel{};
    const bool had_direct_panel = serial_overlay_present_bounds(&old_panel);
    if (!serial_overlay_set_buffered_target(&state.mirror))
    {
        write_serial_string("gpu desktop: selection failed reason=overlay-target\n");
        return false;
    }
    if (!fbdev_set_present_target(&state.mirror))
    {
        write_serial_string("gpu desktop: selection failed reason=fbdev-target\n");
        serial_overlay_set_target(state.firmware);
        return false;
    }
    // A delayed boot takeover may have copied a directly painted panel from
    // GOP. Republish its covered region through fbdev before consuming the mirror.
    if (had_direct_panel) fbdev_present_region(old_panel.x1, old_panel.y1, old_panel.x2, old_panel.y2);
    result = g2d_runtime_start();
    if (result != G2D_OK)
    {
        write_serial_fmt("gpu desktop: selection failed reason=runtime-start status=%d\n", int(result));
        serial_overlay_set_target(state.firmware);
        fbdev_set_present_target(state.firmware);
        return false;
    }
    return true;
}

G2DStatus activate_vega_display(gpu::amd::VegaBackend &backend)
{
    const auto result =
        (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS) ? G2D_OK : backend.install_display();
    if (result == G2D_BUSY) return result;
    const char *mode = backend.direct_scanout() ? "dce" : "gop";
    const char *transfer = backend.device_display_copy() ? "mec" : "cpu";
    write_serial_fmt("gpu amd: display-register mode=%s status=%d transfer=%s\n", mode, int(result), transfer);
    graphics_diagnostics_printf("gpu amd: display-register mode=%s status=%d transfer=%s\n", mode, int(result),
                                transfer);
    if (result != G2D_OK) return result;
    state.output = Output::Accelerated;
    state.announced = state.composed_announced = false;
    state.accelerated_copy_valid = false;
    __atomic_store_n(&live_paint_enabled, true, __ATOMIC_RELEASE);
    state.framebuffer_generation = state.overlay_generation = ~uint64_t(0);
    if (sht_img) refresh_part_sheet(sht_img, 0, 0, state.mirror.horizontal_resolution, state.mirror.vertical_resolution);
    return G2D_OK;
}

void service_vega_display()
{
    if (state.output == Output::None)
    {
        GpuPciDevice pci{};
        gpu::amd::VegaBackend *backend = nullptr;
        const auto ready = gpu::amd::take_vega_renderer(pci, backend);
        if (ready == G2D_PENDING) return;
        if (ready != G2D_OK)
        {
            state.vega_display_pending = false;
            return;
        }
        const auto &framebuffer = *state.firmware;
        const uint64_t bytes = uint64_t(framebuffer.pixels_per_scan_line) * framebuffer.vertical_resolution * 4;
        if (!prepare_display_mirror(framebuffer, bytes))
        {
            const auto stopped = backend->stop();
            write_serial_fmt("gpu amd: startup cleanup stage=%s status=%d\n", stopped.stage, int(stopped.status));
            state.vega_display_pending = false;
            return;
        }
        state.pci = pci;
        state.renderer = backend;
        // The mirror can already produce frames while the executor is busy.
        state.output = Output::FirmwareCpu;
        state.framebuffer_generation = state.overlay_generation = ~uint64_t(0);
        state.vega_registration_started = gpu_now_ns();
    }
    if (state.output != Output::FirmwareCpu && state.output != Output::FirmwareRender)
    {
        state.vega_display_pending = false;
        return;
    }
    auto &backend = *static_cast<gpu::amd::VegaBackend *>(state.renderer);
    if (!state.registered)
    {
        const auto status = backend.install();
        if (status == G2D_BUSY && gpu_now_ns() - state.vega_registration_started < G2D_DEVICE_TIMEOUT_NS) return;
        const auto &pci = state.pci;
        constexpr char message[] = "gpu amd: pci=%04x:%02x:%02x.%x id=%04x:%04x stage=driver-register status=%d\n";
        write_serial_fmt(message, pci.segment, pci.bus, pci.slot, pci.function, pci.vendor, pci.device, int(status));
        graphics_diagnostics_printf(message, pci.segment, pci.bus, pci.slot, pci.function, pci.vendor, pci.device,
                                    int(status));
        if (status != G2D_OK)
        {
            state.vega_display_pending = false;
            state.output = Output::Recovering; // Quiesce the private MEC queue before releasing ownership.
            return;
        }
        state.registered = true;
        graphics_perf_set_renderer(pci.vendor, pci.device);
        state.output = Output::FirmwareRender;
        state.vega_registration_started = gpu_now_ns();
    }
    const auto result = activate_vega_display(backend);
    if (result == G2D_BUSY && gpu_now_ns() - state.vega_registration_started < G2D_DEVICE_TIMEOUT_NS) return;
    state.vega_display_pending = false;
    if (result == G2D_DEVICE_LOST || result == G2D_BUSY) state.output = Output::Recovering;
}

gpu::DisplayPatch display_overlay(const G2DSurfaceDesc &display)
{
    SerialOverlayFrame frame{};
    if (graphics_permissions_active() || !serial_overlay_present_frame(&frame)) return {};
    const auto &bounds = frame.bounds;
    if (bounds.x1 < 0 || bounds.y1 < 0 || bounds.x2 <= bounds.x1 || bounds.y2 <= bounds.y1 ||
        uint32_t(bounds.x2) > display.width || uint32_t(bounds.y2) > display.height)
        return {};
    const G2DSurfaceDesc desc{uint32_t(bounds.x2 - bounds.x1), uint32_t(bounds.y2 - bounds.y1),
                              frame.stride_bytes, display.format, G2D_ALPHA_STRAIGHT};
    gpu::DisplayPatch patch{{}, bounds.x1, bounds.y1};
    g2d_surface_wrap(&patch.source, &desc, const_cast<uint8_t *>(frame.pixels),
                     uint64_t(frame.stride_bytes) * desc.height, G2D_ACCESS_READ);
    return patch;
}

G2DStatus firmware_binding_status(const G2DRect *damage = nullptr)
{
    if (state.pci.vendor == gpu::nvidia::kVendor)
        return static_cast<gpu::nvidia::NvidiaCopyBackend *>(state.renderer)->firmware_output_status();
    if (state.pci.vendor == gpu::amd::kVendor)
        return static_cast<gpu::amd::VegaBackend *>(state.renderer)->firmware_output_status();
    if (state.gen95.firmware_binding_ready && !state.gen95.firmware_binding.current(state.pci, damage))
        return G2D_DEVICE_LOST;
    return G2D_OK;
}

G2DStatus present_firmware(const G2DSurfaceView &input, const FbdevDamageRect *damage,
                           const gpu::DisplayPatch &panel)
{
    G2DRect area{0, 0, input.desc.width, input.desc.height};
    if (damage)
    {
        if (damage->x1 < damage->x2 && damage->y1 < damage->y2 &&
            damage->x2 <= input.desc.width && damage->y2 <= input.desc.height)
            area = {int32_t(damage->x1), int32_t(damage->y1), damage->x2 - damage->x1, damage->y2 - damage->y1};
        else
            __atomic_add_fetch(&state.present_stats.damage_fallbacks, 1ULL, __ATOMIC_RELAXED);
    }
    const auto binding = firmware_binding_status(&area);
    if (binding != G2D_OK) return state.output == Output::FirmwareCpu ? G2D_BUSY : binding;
    G2DSurfaceView target{};
    const auto    &fbc = *state.firmware;
    G2DStatus result = g2d_surface_wrap(&target, &input.desc, fbc.frame_buffer,
                                        input.desc.stride_bytes * input.desc.height, G2D_ACCESS_WRITE);
    const uint64_t began = gpu_now_ns();
    GraphicsPerfScope performance(GFXPERF_MIRROR);
    if (result == G2D_OK)
        result = g2d_blit(&target, area.x, area.y, &input, &area, G2D_COPY_RGBA, 0);
    if (result == G2D_OK) result = panel.paint(target, area);
    __asm__ volatile("sfence" ::: "memory"); // Publish WC writes before consuming the damage generation.
    const uint64_t bytes = result == G2D_OK ? uint64_t(area.width) * area.height * 4 : 0;
    performance.finish(result == G2D_OK, bytes);
    __atomic_add_fetch(&state.present_stats.copy_time_ns, gpu_now_ns() - began, __ATOMIC_RELAXED);
    if (result != G2D_OK)
        __atomic_add_fetch(&state.present_stats.copy_failures, 1ULL, __ATOMIC_RELAXED);
    else
    {
        const bool full = area.x == 0 && area.y == 0 && area.width == input.desc.width &&
                          area.height == input.desc.height;
        __atomic_add_fetch(full ? &state.present_stats.full_copies : &state.present_stats.partial_copies,
                           1ULL, __ATOMIC_RELAXED);
        __atomic_add_fetch(&state.present_stats.copied_bytes, bytes, __ATOMIC_RELAXED);
    }
    return result;
}

G2DStatus start_cpu_output()
{
    // Called only after the previous owner acknowledged quiesce/unregister.
    // Standard VirtIO resource/transfer/scanout needs no shader or 3D context.
    G2DStatus result;
    if (state.pci.vendor == 0x1af4)
    {
        result = state.cpu_bound ? state.virtio_cpu.restart(false) : state.virtio_cpu.start(state.pci, false);
        if (result == G2D_OK) state.cpu_bound = true;
        G2DSurfaceDesc desc = mirror_view().desc;
        desc.stride_bytes   = uint64_t(desc.width) * 4;
        if (result == G2D_OK) result = state.virtio_cpu.create(desc, false, 0, &state.cpu_scanout);
        if (result == G2D_OK) state.output = Output::VirtioCpu;
    }
    else if (state.pci.vendor == 0x8086)
    {
        // A fault can lose the private front's pixels while still restoring
        // the firmware address/layout safely. This owner redraws the mirror;
        // a lost GPU-only scene remains gated by cpu_rebuild_pending below.
        // Never equate an unsuccessful content checkpoint with an unsafe
        // address, or let an unacknowledged stop authorize firmware writes.
        if (state.renderer == &state.skylake)
        {
            // The verified GOP-only route never replaced the firmware plane.
            // Its aperture can return after stop; present_firmware waits for it.
            const bool gen95_gop = state.gen95.firmware_binding_ready && !state.gen95.scanout;
            result = gen95_gop || state.skylake.firmware_output_restored() ? G2D_OK : G2D_DEVICE_LOST;
        }
        else
            result = state.haswell.firmware_output_restored() ? G2D_OK : G2D_DEVICE_LOST;
        if (result == G2D_OK) state.output = Output::FirmwareCpu;
    }
    else if (state.pci.vendor == gpu::nvidia::kVendor || state.pci.vendor == gpu::amd::kVendor)
    {
        // Keep waiting with the renderer retired until the retained console
        // can safely receive the rebuilt CPU frame.
        result = firmware_binding_status();
        if (result != G2D_OK) return G2D_BUSY;
        state.output = Output::FirmwareCpu;
    }
    else
    {
        result = state.cpu_bound ? state.vmware_cpu.restart()
                                 : state.vmware_cpu.start(state.pci, state.mirror.horizontal_resolution,
                                                          state.mirror.vertical_resolution);
        if (result == G2D_OK)
        {
            state.cpu_bound = true;
            state.output    = Output::VmwareCpu;
        }
    }
    if (result != G2D_OK) state.output = Output::Lost;
    if (state.output == Output::FirmwareCpu && state.restart_mode == DisplayState::RestartMode::IntelGen95)
        cursor_handoff.request_software_retirement();
    state.cpu_visible = false;
    state.retry_after = 0;
    write_serial_fmt("gpu desktop: CPU display recovery status=%d\n", int(result));
    return result;
}

void finish_failed_initialization(G2DStatus stopped, bool retry_display_query)
{
    if (stopped == G2D_OK)
    {
        if (state.pci.vendor == 0x8086)
        {
            const bool preserved = state.renderer == &state.skylake ? state.skylake.firmware_output_preserved()
                                                                    : state.haswell.firmware_output_preserved();
            if (state.gen95.firmware_binding_ready || preserved)
                start_cpu_output(); // Keep composition in RAM even when no renderer can be registered.
            else
            {
                // Admission may fail before an owner exists. Preserve the
                // legacy direct-output behavior in that early-boot case.
                serial_overlay_set_target(state.firmware);
                fbdev_set_present_target(state.firmware);
                state.output = Output::None;
            }
        }
        else
        {
            start_cpu_output();
            if (retry_display_query && state.output == Output::VirtioCpu)
            {
                state.restart_mode = DisplayState::RestartMode::StartupDisplayQuery;
                write_serial_string("gpu desktop: startup acceleration retry enabled after VirGL display query timeout\n");
            }
        }
    }
    else
        state.output = Output::Lost;
}

void begin_recovery()
{
    __atomic_store_n(&live_paint_enabled, false, __ATOMIC_RELEASE);
    if (state.pci.vendor == gpu::nvidia::kVendor)
    {
        __atomic_store_n(&nvidia_paint_enabled, false, __ATOMIC_RELEASE);
        state.nvidia_stage = NvidiaStage::Inactive;
    }
    cursor_handoff.allow(false);
    state.output                 = Output::Recovering;
    state.restored_frame_pending = false;
    state.accelerated_copy_valid = false;
    if (state.registered)
    {
        const G2DStatus result = g2d_unregister_driver(state.renderer);
        if (result != G2D_OK) return; // BUSY or failed quiesce retains the old owner and every DMA reference.
        state.registered       = false;
        state.renderer_stopped = true;
    }
    else if (!state.renderer_stopped)
    {
        // A failed restart may have published queues without registering a
        // renderer. It still owns the device until reset is acknowledged.
        G2DStatus result;
        if (state.pci.vendor == gpu::nvidia::kVendor)
            result = static_cast<gpu::nvidia::NvidiaCopyBackend *>(state.renderer)->stop().status;
        else if (state.pci.vendor == gpu::amd::kVendor)
            result = static_cast<gpu::amd::VegaBackend *>(state.renderer)->stop().status;
        else
            result = state.pci.vendor == 0x1af4             ? state.virgl.stop()
                     : state.renderer == &state.skylake    ? state.skylake.stop()
                     : state.pci.vendor == 0x8086           ? state.haswell.stop()
                                                            : state.vmware.stop();
        if (result != G2D_OK) return;
        state.renderer_stopped = true;
    }
    start_cpu_output();
    state.framebuffer_generation = state.overlay_generation = ~uint64_t(0);
}

void schedule_nvidia_restart(uint64_t now)
{
    constexpr uint64_t delays[] = {2000000000ULL, 8000000000ULL, 30000000000ULL};
    if (state.nvidia_stage != NvidiaStage::Inactive || state.registered)
        return;

    auto &backend = *static_cast<gpu::nvidia::NvidiaCopyBackend *>(state.renderer);
    // A previous restart can leave private GPU work awaiting a fence or RM
    // release. Retry retirement while the CPU keeps publishing through GOP.
    if (!state.renderer_stopped) state.renderer_stopped = backend.stop().status == G2D_OK;
    if (!state.renderer_stopped || !state.cpu_visible || state.cpu_rebuild_pending ||
        state.restart_attempts >= sizeof(delays) / sizeof(delays[0]) || !backend.can_restart())
        return;
    if (!state.retry_after)
    {
        state.retry_after = now + delays[state.restart_attempts];
        return;
    }
    if (now < state.retry_after) return;
    state.retry_after = 0;
    ++state.restart_attempts;
    if (gpu::nvidia::start_display_restart())
    {
        state.nvidia_stage = NvidiaStage::Restarting;
        state.renderer_stopped = false;
    }
}

void service_nvidia_display()
{
    switch (state.nvidia_stage)
    {
    case NvidiaStage::Inactive:
        return;
    case NvidiaStage::Starting:
    {
        gpu::nvidia::ReadyRenderer ready{};
        const auto status = gpu::nvidia::take_renderer(ready);
        if (status == G2D_PENDING) return;
        state.nvidia_stage = NvidiaStage::Inactive;
        if (status != G2D_OK) return;

        const auto &framebuffer = *state.firmware;
        const uint64_t bytes = uint64_t(framebuffer.pixels_per_scan_line) * framebuffer.vertical_resolution * 4;
        if (!prepare_display_mirror(framebuffer, bytes))
        {
            const auto stopped = ready.renderer->stop();
            write_serial_fmt("gpu nvidia: startup cleanup stage=%s status=%d\n", stopped.stage, int(stopped.status));
            return;
        }
        state.pci = ready.pci;
        state.renderer = ready.renderer;
        state.nvidia_has_scanout = ready.has_scanout;
        state.output = Output::FirmwareCpu;
        state.framebuffer_generation = state.overlay_generation = ~uint64_t(0);
        state.nvidia_stage = NvidiaStage::Registering;
        state.nvidia_registration_started = gpu_now_ns();
        break;
    }
    case NvidiaStage::Restarting:
    {
        // The worker owns the unregistered channels until it publishes the result.
        const auto status = gpu::nvidia::display_restart_status();
        if (status == G2D_PENDING) return;
        if (status != G2D_OK)
        {
            auto &backend = *static_cast<gpu::nvidia::NvidiaCopyBackend *>(state.renderer);
            state.renderer_stopped = backend.retired();
            state.nvidia_stage = NvidiaStage::Inactive;
            return;
        }
        state.nvidia_stage = NvidiaStage::Registering;
        state.nvidia_registration_started = gpu_now_ns();
        break;
    }
    case NvidiaStage::Registering:
        break;
    }

    auto &backend = *static_cast<gpu::nvidia::NvidiaCopyBackend *>(state.renderer);
    const auto retry_busy = [](G2DStatus status) {
        return status == G2D_BUSY && gpu_now_ns() - state.nvidia_registration_started < G2D_DEVICE_TIMEOUT_NS;
    };
    if (!state.registered)
    {
        const auto status = backend.install();
        if (retry_busy(status)) return;
        const auto &pci = state.pci;
        constexpr char message[] = "gpu nvidia: pci=%04x:%02x:%02x.%x id=%04x:%04x stage=driver-register status=%d\n";
        write_serial_fmt(message, pci.segment, pci.bus, pci.slot, pci.function, pci.vendor, pci.device, int(status));
        graphics_diagnostics_printf(message, pci.segment, pci.bus, pci.slot, pci.function, pci.vendor, pci.device,
                                    int(status));
        if (status != G2D_OK)
        {
            begin_recovery();
            return;
        }
        state.registered = true;
        state.output = Output::FirmwareRender;
        state.nvidia_registration_started = gpu_now_ns();
        graphics_perf_set_renderer(state.pci.vendor, state.pci.device);
    }
    if (state.nvidia_has_scanout)
    {
        const char *mode = backend.native_display() ? "console" : "hybrid";
        // The matched kernel accepted both tables together. Older kernels
        // ignore the optional tail and still need the separate registration.
        const auto status =
            (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS) ? G2D_OK : backend.install_display();
        if (retry_busy(status)) return;
        constexpr char message[] = "gpu nvidia: display-register mode=%s status=%d attempt=%u\n";
        write_serial_fmt(message, mode, int(status), state.restart_attempts);
        graphics_diagnostics_printf(message, mode, int(status), state.restart_attempts);
        if (status != G2D_OK && status != G2D_BUSY && status != G2D_UNSUPPORTED)
        {
            begin_recovery();
            return;
        }
        if (status == G2D_OK)
        {
            state.output = Output::Accelerated;
            state.announced = state.composed_announced = false;
            state.restored_frame_pending = state.restart_attempts != 0;
            state.accelerated_copy_valid = false;
            state.framebuffer_generation = state.overlay_generation = ~uint64_t(0);
            __atomic_store_n(&nvidia_paint_enabled, true, __ATOMIC_RELEASE);
            __atomic_store_n(&live_paint_enabled, true, __ATOMIC_RELEASE);
            if (sht_img)
                refresh_part_sheet(sht_img, 0, 0, state.mirror.horizontal_resolution, state.mirror.vertical_resolution);
        }
    }
    state.nvidia_stage = NvidiaStage::Inactive;
}

void service_vega_restart(uint64_t now)
{
    constexpr uint64_t delays[] = {2000000000ULL, 8000000000ULL, 30000000000ULL};
    auto &backend = *static_cast<gpu::amd::VegaBackend *>(state.renderer);
    if (!state.vega_restart_pending)
    {
        if (!state.renderer_stopped || state.registered || !state.cpu_visible || state.cpu_rebuild_pending ||
            state.restart_attempts >= sizeof(delays) / sizeof(delays[0]) || !backend.can_restart())
            return;
        if (!state.retry_after)
        {
            state.retry_after = now + delays[state.restart_attempts];
            return;
        }
        // A temporary scanout change can make the last CPU frame invisible.
        // Wait for the binding before spending a hardware restart attempt.
        if (now < state.retry_after || backend.firmware_output_status() != G2D_OK) return;
        state.retry_after = 0;
        ++state.restart_attempts;
        state.vega_restart_pending = gpu::amd::start_vega_restart();
        if (state.vega_restart_pending)
        {
            state.renderer_stopped = false;
            state.vega_registration_started = 0;
        }
        return;
    }

    G2DStatus status = gpu::amd::vega_restart_status();
    if (status == G2D_PENDING) return;
    if (status == G2D_OK && !state.registered)
    {
        // The private self-test can outlast the executor admission budget.
        if (!state.vega_registration_started) state.vega_registration_started = now;
        status = backend.install();
        if (status == G2D_BUSY && now - state.vega_registration_started < G2D_DEVICE_TIMEOUT_NS) return;
        state.registered = status == G2D_OK;
        if (state.registered) state.vega_registration_started = now;
    }
    if (status == G2D_OK)
    {
        status = activate_vega_display(backend);
        if (status == G2D_BUSY && now - state.vega_registration_started < G2D_DEVICE_TIMEOUT_NS) return;
    }
    state.vega_restart_pending = false;
    const char *mode = backend.direct_scanout() ? "dce" : "gop";
    const char *transfer = backend.device_display_copy() ? "mec" : "cpu";
    write_serial_fmt("gpu amd: acceleration restart attempt=%u mode=%s transfer=%s status=%d\n",
                     state.restart_attempts, mode, transfer, int(status));
    graphics_diagnostics_printf("gpu amd: acceleration restart attempt=%u mode=%s transfer=%s status=%d\n",
                                state.restart_attempts, mode, transfer, int(status));
    if (status != G2D_OK)
    {
        // A failed test can leave private commands in flight. Retry quiesce
        // before permitting another attempt to touch this workspace.
        state.renderer_stopped = backend.retired();
        if (!state.renderer_stopped || state.registered) begin_recovery();
    }
}

G2DStatus prepare_intel_gen95(gpu::SkylakeBackend &backend, const GpuPciDevice &pci,
                              const G2DSurfaceView &firmware, uint64_t physical, bool startup, bool &scanout,
                              gpu::SkylakeFirmwareBinding &firmware_binding,
                              const gpu::IntelRegisterIo *transport)
{
    scanout = false;
    const auto initialized = backend.initialize(pci, transport, true, {physical, firmware.bytes});
    if (startup) write_serial_fmt("gpu desktop: init step=gen95-initialize status=%d\n", int(initialized));
    if (initialized != G2D_OK) return initialized;
    if (startup) backend.capture_firmware_binding(firmware_binding, firmware.desc, physical, transport);
    if (!startup && !backend.composite_ready()) return G2D_UNSUPPORTED;
    const auto display = backend.configure_display(firmware.desc, physical);
    if (startup) write_serial_fmt("gpu desktop: init step=display-configure status=%d\n", int(display));
    scanout = display == G2D_OK;
    if (display != G2D_UNSUPPORTED && display != G2D_NO_MEMORY) return display;

    // A private scanout allocation failure leaves the firmware plane live.
    // Keep the tested renderer and try a BCS copy into the firmware aperture.
    // Configure the GOP mapping while no executor owns this device. Once
    // drawing is published, display registration only touches the executor.
    const auto gop = backend.configure_firmware_display(firmware, physical);
    if (startup)
    {
        write_serial_fmt("gpu intel gen9.5: gop-configure status=%d\n", int(gop));
        if (gop == G2D_UNSUPPORTED || gop == G2D_INVALID) return G2D_OK;
    }
    return gop;
}

void intel_gen95_prepare_worker(void *)
{
    // The self-tests and scanout preparation only write private surfaces.
    // The display worker continues to publish through the current GOP mapping.
    auto &admission = state.gen95;
    const auto desc = mirror_view().desc;
    const G2DSurfaceView firmware{desc, state.firmware->frame_buffer, desc.stride_bytes * desc.height, G2D_ACCESS_WRITE};
    const uint64_t physical = uint64_t(virt_to_phys(uint64_t(firmware.pixels)));
    const auto status = prepare_intel_gen95(state.skylake, state.pci, firmware, physical, admission.startup,
                                           admission.scanout, admission.firmware_binding, nullptr);
    if (!admission.startup) write_serial_fmt("gpu intel gen9.5: restart self-test status=%d\n", int(status));
    __atomic_store_n(&admission.status, int32_t(status), __ATOMIC_RELEASE);
}

void start_intel_gen95_preparation(bool startup)
{
    auto &admission = state.gen95;
    admission.startup = startup;
    __atomic_store_n(&admission.status, int32_t(G2D_PENDING), __ATOMIC_RELAXED);
    const auto worker = int64_t(create_kernel_worker((void *)intel_gen95_prepare_worker, nullptr,
                                                     startup ? "intel-gen95" : "intel-gen95-restart"));
    if (worker < 0)
    {
        write_serial_fmt("gpu intel gen9.5: %s worker rejected status=%lld\n", startup ? "startup" : "restart",
                         (long long)worker);
        return;
    }
    state.renderer_stopped = false;
    admission.stage = Gen95Stage::Preparing;
}

bool check_gen95_recovery_binding()
{
    if (firmware_binding_status() == G2D_OK) return true;
    if (state.cpu_visible)
        graphics_diagnostics_printf("gpu intel gen9.5: waiting for original GOP aperture binding\n");
    state.cpu_visible = false;
    state.retry_after = 0;
    state.framebuffer_generation = ~uint64_t(0);
    return false;
}

void service_intel_gen95_display(uint64_t now)
{
    auto &admission = state.gen95;
    if (admission.stage == Gen95Stage::Inactive)
    {
        constexpr uint64_t delays[] = {2000000000ULL, 8000000000ULL, 30000000000ULL};
        if (state.restart_mode != DisplayState::RestartMode::IntelGen95 || !state.renderer_stopped ||
            state.registered || !state.cpu_visible || state.cpu_rebuild_pending || !cursor_handoff.software_retired() ||
            state.restart_attempts >= sizeof(delays) / sizeof(delays[0]))
            return;
        if (!state.retry_after)
        {
            state.retry_after = now + delays[state.restart_attempts];
            return;
        }
        if (now < state.retry_after || !check_gen95_recovery_binding()) return;
        state.retry_after = 0;
        ++state.restart_attempts;
        start_intel_gen95_preparation(false);
        return;
    }

    auto status = G2DStatus(__atomic_load_n(&admission.status, __ATOMIC_ACQUIRE));
    if (admission.stage == Gen95Stage::Preparing)
    {
        if (status == G2D_PENDING) return;
        // Startup publishes the snapshot once, with the same acquire as the
        // prepared queues. It stays immutable while later self-tests run.
        if (admission.startup) admission.firmware_binding_ready = admission.firmware_binding.captured();
        admission.stage = Gen95Stage::Registering;
        admission.registration_started = now;
    }

    const bool startup = admission.startup, scanout = admission.scanout;
    if (status == G2D_OK && admission.firmware_binding_ready &&
        (!check_gen95_recovery_binding() || (!startup && !state.cpu_visible)))
    {
        // A disconnected aperture is separate from an executor registration
        // timeout. Preserve the prepared queues until software output is current.
        admission.registration_started = now;
        return;
    }
    const auto retry_busy = [&](G2DStatus result) {
        return result == G2D_BUSY && now - admission.registration_started < G2D_DEVICE_TIMEOUT_NS;
    };
    if (status == G2D_OK && !state.registered)
    {
        status = state.skylake.install(true);
        if (retry_busy(status)) return;
        if (startup) write_serial_fmt("gpu desktop: init step=driver-register status=%d\n", int(status));
        state.registered = status == G2D_OK;
        admission.registration_started = now;
    }

    bool firmware_render = false;
    if (status == G2D_OK)
    {
        status = (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS) ? G2D_OK : state.skylake.install_display();
        if (retry_busy(status)) return;
        if (startup)
        {
            if (scanout) write_serial_fmt("gpu desktop: init step=display-register status=%d\n", int(status));
            else
            {
                const char *transfer = state.skylake.firmware_device_copy() ? "bcs" : "cpu";
                constexpr char message[] = "gpu intel gen9.5: display-register mode=gop status=%d transfer=%s\n";
                write_serial_fmt(message, int(status), transfer);
                graphics_diagnostics_printf(message, int(status), transfer);
                // A tested renderer can still serve drawing when GOP cannot
                // accept a display callback, including a BCS-only startup.
                firmware_render = status != G2D_OK && status != G2D_DEVICE_LOST && status != G2D_TIMED_OUT;
                if (firmware_render) status = G2D_OK;
            }
        }
    }

    admission.stage = Gen95Stage::Inactive;
    if (startup)
        write_serial_fmt("gpu desktop: initialize vendor=%x device=%x status=%d\n", state.pci.vendor, state.pci.device,
                         int(status));
    else
    {
        const char *mode = scanout ? "scanout" : "gop";
        const char *transfer = scanout || state.skylake.firmware_device_copy() ? "bcs" : "cpu";
        constexpr char message[] = "gpu intel gen9.5: acceleration restart attempt=%u mode=%s transfer=%s status=%d\n";
        write_serial_fmt(message, state.restart_attempts, mode, transfer, int(status));
        graphics_diagnostics_printf(message, state.restart_attempts, mode, transfer, int(status));
    }
    if (status != G2D_OK)
    {
        if (startup && !state.registered)
        {
            const auto stopped = state.skylake.stop();
            state.renderer_stopped = stopped == G2D_OK;
            finish_failed_initialization(stopped, false);
        }
        else
            begin_recovery();
        return;
    }

    if (startup) graphics_perf_set_renderer(state.pci.vendor, state.pci.device);
    state.output = firmware_render ? Output::FirmwareRender : Output::Accelerated;
    state.announced = false;
    state.composed_announced = false;
    state.accelerated_copy_valid = false;
    state.framebuffer_generation = state.overlay_generation = ~uint64_t(0);
    if (firmware_render)
    {
        write_serial_string("gpu desktop: renderer active; firmware display retained\n");
        return;
    }
    if (startup && state.skylake.composite_ready()) state.restart_mode = DisplayState::RestartMode::IntelGen95;
    cursor_handoff.allow(scanout);
    __atomic_store_n(&live_paint_enabled, true, __ATOMIC_RELEASE);
    if (sht_img) refresh_part_sheet(sht_img, 0, 0, state.mirror.horizontal_resolution, state.mirror.vertical_resolution);
}

void restart_acceleration(uint64_t now)
{
    using RestartMode = DisplayState::RestartMode;
    constexpr uint64_t delays[]      = {2000000000ULL, 8000000000ULL, 30000000000ULL};
    constexpr uint32_t max_attempts = sizeof(delays) / sizeof(delays[0]);
    const bool         virtio       = state.pci.vendor == 0x1af4;
    if (state.output == Output::VirtioCpu || state.output == Output::VmwareCpu)
    {
        if (state.restart_mode == RestartMode::Disabled || !state.cpu_visible || state.restart_attempts >= max_attempts)
            return;
        if (!state.retry_after)
        {
            state.retry_after = now + delays[state.restart_attempts];
            write_serial_fmt("gpu desktop: acceleration retry scheduled attempt=%u delay_ms=%llu\n",
                             state.restart_attempts + 1, delays[state.restart_attempts] / 1000000);
            return;
        }
        if (now < state.retry_after) return;
        ++state.restart_attempts;
        state.output              = virtio ? Output::VirtioRestarting : Output::VmwareRestarting;
        state.restart_wait_logged = false;
        write_serial_fmt("gpu desktop: acceleration retry attempt=%u\n", state.restart_attempts);
    }
    // The independent CPU owner has displayed a complete frame. Stop it and
    // retire its scanout before reusing the original renderer's PCI binding.
    // A failed reset retains both owners' storage and never starts new queues.
    G2DStatus result = virtio ? state.virtio_cpu.stop() : state.vmware_cpu.stop();
    if (result != G2D_OK)
    {
        if (!state.restart_wait_logged)
            write_serial_fmt("gpu desktop: acceleration retry waiting for CPU stop status=%d; resources retained\n",
                             int(result));
        state.restart_wait_logged = true;
        return;
    }
    if (virtio)
    {
        state.virtio_cpu.release(state.cpu_scanout);
        state.cpu_scanout = nullptr;
    }
    state.renderer_stopped = false;
    result                 = virtio ? state.virgl.restart() : state.vmware.restart();
    const bool display_query_timeout =
        virtio && result == G2D_TIMED_OUT && state.virgl.startup_display_query_timed_out();
    if (result == G2D_OK)
        result =
            virtio
                ? state.virgl.configure_display(state.mirror.horizontal_resolution, state.mirror.vertical_resolution)
                : state.vmware.configure_display(state.mirror.horizontal_resolution, state.mirror.vertical_resolution);
    if (result == G2D_OK) result = virtio ? state.virgl.install() : state.vmware.install();
    if (result == G2D_OK) state.registered = true;
    if (result == G2D_OK) result = virtio ? state.virgl.install_display() : state.vmware.install_display();
    write_serial_fmt("gpu desktop: acceleration retry attempt=%u status=%d\n", state.restart_attempts, int(result));
    if (result == G2D_OK)
    {
        state.output                 = Output::Accelerated;
        state.restart_mode           = RestartMode::Runtime;
        state.restored_frame_pending = true;
        state.accelerated_copy_valid = false;
        state.framebuffer_generation = state.overlay_generation = ~uint64_t(0);
    }
    else
    {
        if (state.restart_mode == RestartMode::StartupDisplayQuery && !display_query_timeout)
        {
            state.restart_mode = RestartMode::Disabled;
            write_serial_fmt("gpu desktop: startup acceleration retry stopped status=%d\n", int(result));
        }
        begin_recovery();
        if (state.restart_attempts == max_attempts)
            write_serial_fmt("gpu desktop: acceleration retry budget exhausted; CPU recovery selected\n");
    }
}

G2DStatus present_accelerated(const G2DSurfaceView &input, bool overlay_changed, const gpu::DisplayPatch &panel)
{
    G2DSurfaceMap map{};
    G2DStatus     result = g2d_cpu_begin(state.surface, G2D_ACCESS_WRITE, &map);
    if (result != G2D_OK)
    {
        __atomic_add_fetch(&state.present_stats.map_failures, 1ULL, __ATOMIC_RELAXED);
        return result; // Do not consume damage before the Surface lease succeeds.
    }

    const bool copy_valid        = state.accelerated_copy_valid;
    state.accelerated_copy_valid = false;
    G2DRect area{0, 0, input.desc.width, input.desc.height};
    const bool nvidia_regions = state.pci.vendor == gpu::nvidia::kVendor &&
                                (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS);
    if (state.pci.vendor == 0x15ad || state.pci.vendor == 0x8086 || state.pci.vendor == gpu::amd::kVendor ||
        nvidia_regions)
    {
        // Keep the CPU authority complete, including pixels outside this update.
        // A failed copy/publication/queue admission forces the next copy full,
        // so consuming this union cannot strand a previously modified region.
        FbdevDamageRect damage{};
        const bool      have_damage = fbdev_take_present_damage(&damage);
        if (copy_valid && !overlay_changed)
        {
            if (have_damage && damage.x1 < damage.x2 && damage.y1 < damage.y2 && damage.x2 <= input.desc.width &&
                damage.y2 <= input.desc.height)
                area = {int32_t(damage.x1), int32_t(damage.y1), damage.x2 - damage.x1, damage.y2 - damage.y1};
            else
                __atomic_add_fetch(&state.present_stats.damage_fallbacks, 1ULL, __ATOMIC_RELAXED);
        }
    }

    const uint64_t started = gpu_now_ns();
    GraphicsPerfScope copy_performance(GFXPERF_MIRROR);
    result                 = g2d_blit(&map.view, area.x, area.y, &input, &area, G2D_COPY_RGBA, 0);
    if (result == G2D_OK) result = panel.paint(map.view, area);
    copy_performance.finish(result == G2D_OK, result == G2D_OK ? uint64_t(area.width) * area.height * 4 : 0);
    __atomic_add_fetch(&state.present_stats.copy_time_ns, gpu_now_ns() - started, __ATOMIC_RELAXED);
    if (result == G2D_OK)
    {
        const bool full =
            area.x == 0 && area.y == 0 && area.width == input.desc.width && area.height == input.desc.height;
        if (full)
            __atomic_add_fetch(&state.present_stats.full_copies, 1ULL, __ATOMIC_RELAXED);
        else
            __atomic_add_fetch(&state.present_stats.partial_copies, 1ULL, __ATOMIC_RELAXED);
        __atomic_add_fetch(&state.present_stats.copied_bytes, uint64_t(area.width) * area.height * 4, __ATOMIC_RELAXED);
    }
    const G2DRect   empty{};
    const G2DStatus ended = g2d_cpu_end(&map, result == G2D_OK ? &area : &empty);
    if (ended != G2D_OK && map.surface) g2d_cpu_end(&map, &empty);
    if (result == G2D_OK) result = ended;
    if (result != G2D_OK)
    {
        __atomic_add_fetch(&state.present_stats.copy_failures, 1ULL, __ATOMIC_RELAXED);
        return result;
    }
    // The CPU authority stays complete. Optional damage callbacks can upload
    // and present this version's union; older backends retain full updates.
    const auto pending_performance = graphics_perf_begin(GFXPERF_PRESENT_FENCE);
    const uint64_t timing_submit_ns = gpu_now_ns();
    result                         = g2d_submit_present(state.surface, nullptr, 0, &state.pending);
    if (result != G2D_OK)
    {
        // BUSY rejected admission without running a display callback. Retry a
        // complete authority copy; only actual submission errors are failures.
        if (result == G2D_BUSY)
            graphics_perf_cancel(GFXPERF_PRESENT_FENCE, pending_performance);
        else
        {
            graphics_perf_end(GFXPERF_PRESENT_FENCE, pending_performance, 0, false);
            __atomic_add_fetch(&state.present_stats.present_failures, 1ULL, __ATOMIC_RELAXED);
        }
        return result;
    }
    state.pending_performance    = pending_performance;
    frame_timing.submit(timing_submit_ns, fbdev_present_generation());
    state.accelerated_copy_valid = true;
    __atomic_add_fetch(&state.present_stats.queued_presents, 1ULL, __ATOMIC_RELAXED);
    return G2D_OK;
}

G2DStatus ensure_composed_surface(G2DSurface **surface, uint32_t width, uint32_t height, uint32_t format)
{
    G2DSurfaceDesc desc{};
    if (*surface && g2d_surface_describe(*surface, &desc) == G2D_OK && desc.width == width && desc.height == height &&
        desc.format == format)
        return G2D_OK;
    desc                        = {width, height, uint64_t(width) * 4, format, G2D_ALPHA_STRAIGHT};
    G2DSurface     *replacement = nullptr;
    const G2DStatus result      = g2d_surface_create(&desc, &replacement);
    if (result != G2D_OK) return result;
    g2d_surface_release(*surface);
    *surface = replacement;
    return G2D_OK;
}

G2DStatus copy_composed_patch(G2DSurface *surface, const G2DSurfaceView &input, const G2DRect &rect, int32_t x,
                              int32_t y)
{
    G2DSurfaceMap map{};
    G2DStatus     result = g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &map);
    if (result != G2D_OK) return result;
    result = g2d_blit(&map.view, x, y, &input, &rect, G2D_COPY_RGBA, 0);
    const G2DRect   dirty{x, y, result == G2D_OK ? rect.width : 0, result == G2D_OK ? rect.height : 0};
    const G2DStatus ended = g2d_cpu_end(&map, &dirty);
    const G2DRect   empty{};
    if (ended != G2D_OK && map.surface) g2d_cpu_end(&map, &empty);
    return result == G2D_OK ? ended : result;
}

G2DStatus upload_display_patch(const gpu::DisplayPatch &panel)
{
    const auto &desc = panel.source.desc;
    const G2DStatus result = ensure_composed_surface(&state.overlay_surface, desc.width, desc.height, desc.format);
    if (result != G2D_OK) return result;
    return copy_composed_patch(state.overlay_surface, panel.source, {0, 0, desc.width, desc.height}, 0, 0);
}

void release_composed_patch_surfaces(uint32_t keep)
{
    for (uint32_t i = keep; i < G2D_DISPLAY_MAX_REGIONS; ++i)
    {
        g2d_surface_release(state.composed_patch_surfaces[i]);
        state.composed_patch_surfaces[i] = nullptr;
    }
}

G2DStatus prepare_composed_patches(G2DCommand *commands, G2DSurface *scene, const G2DSurfaceView &input,
                                   const G2DDamage &patches)
{
    // A fresh device object uploads its entire source. For a small update
    // each source therefore spans just the pixels consumed by its command.
    // Bound the retained staging pixels by the size of one screen.
    uint64_t remaining = uint64_t(input.desc.width) * input.desc.height;
    bool cropped = graphics_gpu_live_paint_enabled();
    for (uint32_t i = 0; cropped && i < patches.count; ++i)
    {
        const uint64_t pixels = g2d_damage_pixels(patches.regions[i]);
        if (pixels >= remaining)
        {
            cropped = false;
            break;
        }
        remaining -= pixels;
    }
    if (cropped)
    {
        for (uint32_t i = 0; i < patches.count; ++i)
        {
            const auto &rect = patches.regions[i];
            if (ensure_composed_surface(&state.composed_patch_surfaces[i], rect.width, rect.height,
                                        input.desc.format) != G2D_OK)
            {
                // The existing screen transfer surface can serve this batch
                // if allocating individual staging surfaces fails.
                cropped = false;
                break;
            }
        }
    }
    release_composed_patch_surfaces(cropped ? patches.count : 0);
    for (uint32_t i = 0; i < patches.count; ++i)
    {
        const auto &rect = patches.regions[i];
        G2DSurface *source = cropped ? state.composed_patch_surfaces[i] : state.surface;
        const G2DRect from{cropped ? 0 : rect.x, cropped ? 0 : rect.y, rect.width, rect.height};
        const G2DStatus result = copy_composed_patch(source, input, rect, from.x, from.y);
        if (result != G2D_OK) return result;
        commands[i] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, scene, source, from, rect.x, rect.y, {}, 0};
    }
    return G2D_OK;
}

G2DStatus submit_resident_overlay(G2DSurface *scene, const G2DSurfaceDesc &display, const gpu::DisplayPatch &panel,
                                 const G2DDamage &damage, const G2DCommand *scene_patches, uint32_t patch_count,
                                 uint64_t generation, G2DFence **completion)
{
    // Scene and decorated output both remain resident. The output can reuse
    // pixels outside the damage only when it represents this very scene.
    const bool      stable = state.overlay_output_valid && scene == state.composed_surface;
    const G2DDamage areas  = stable ? damage : g2d_display_damage(display, nullptr, 0);
    const uint32_t width = panel.source.desc.width, height = panel.source.desc.height;
    const G2DRect panel_rect{panel.x, panel.y, width, height};
    const bool update_overlay = !stable || generation != state.overlay_generation;
    if (update_overlay)
    {
        const G2DStatus result = upload_display_patch(panel);
        if (result != G2D_OK) return result;
    }
    const G2DStatus result =
        ensure_composed_surface(&state.overlay_output, display.width, display.height, display.format);
    if (result != G2D_OK) return result;

    static_assert(3 * G2D_DISPLAY_MAX_REGIONS + 1 <= G2D_MAX_COMMANDS);
    G2DCommand commands[3 * G2D_DISPLAY_MAX_REGIONS + 1]{};
    uint32_t count = 0;
    for (; count < patch_count; ++count) commands[count] = scene_patches[count];
    for (uint32_t i = 0; i < areas.count; ++i)
    {
        const auto &area = areas.regions[i];
        commands[count++] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, state.overlay_output, scene, area, area.x,
                             area.y, {}, 0};
    }
    if (update_overlay)
        commands[count++] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, state.overlay_output, state.overlay_surface,
                             {0, 0, width, height}, panel.x, panel.y, {}, 0};
    else
    {
        // Restore only the unchanged panel pixels the scene has overwritten.
        for (uint32_t i = 0; i < areas.count; ++i)
        {
            const auto covered = g2d_damage_intersection(areas.regions[i], panel_rect);
            if (!covered.width || !covered.height) continue;
            const G2DRect source{covered.x - panel.x, covered.y - panel.y, covered.width, covered.height};
            commands[count++] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, state.overlay_output,
                                 state.overlay_surface, source, covered.x, covered.y, {}, 0};
        }
    }
    return g2d_submit_device_frame(commands, count, nullptr, 0, completion);
}

G2DStatus queue_composed_overlay_present()
{
    auto &retry = state.scene_patch_retry;
    if (retry.phase == ScenePatchRetry::Render)
    {
        const G2DStatus result =
            g2d_submit_device_frame(retry.commands, retry.count, nullptr, 0, &state.overlay_pending);
        if (result != G2D_OK) return result;
        retry.count = 0;
        retry.phase = ScenePatchRetry::Present;
        state.overlay_output_pending = false;
        state.overlay_present_generation = 0;
    }
    // A merge may have been accepted before presentation admission failed.
    // If the panel was then hidden or suppressed, keep the dependency (it
    // may include a scene patch) but submit the clean scene.
    SerialOverlayFrame frame{};
    if (state.overlay_output_pending && (graphics_permissions_active() || !serial_overlay_present_frame(&frame)))
    {
        state.overlay_output_pending = false;
        state.overlay_present_generation = 0;
    }
    G2DSurface     *target      = state.overlay_output_pending ? state.overlay_output : state.composed_surface;
    const auto      performance = graphics_perf_begin(GFXPERF_PRESENT_FENCE);
    const uint64_t  submitted   = gpu_now_ns();
    const G2DStatus result      = g2d_submit_present(target, state.overlay_pending ? &state.overlay_pending : nullptr,
                                                state.overlay_pending ? 1 : 0, &state.pending);
    if (result != G2D_OK)
    {
        graphics_perf_cancel(GFXPERF_PRESENT_FENCE, performance);
        return result; // Accepted merge work stays owned while admission retries.
    }
    // Keep enough information to distinguish a panel-only merge failure
    // from a failed scanout or a lost update to the clean scene.
    if (state.retain_overlay_merge)
        state.pending_overlay_merge = state.overlay_pending;
    else
        g2d_fence_release(state.overlay_pending);
    state.retain_overlay_merge   = false;
    state.overlay_output_valid   = state.overlay_output_pending;
    state.overlay_pending        = nullptr;
    state.overlay_output_pending = false;
    state.pending_performance    = performance;
    state.framebuffer_generation = state.overlay_framebuffer_generation;
    state.overlay_generation     = state.overlay_present_generation;
    state.accelerated_copy_valid = false;
    frame_timing.submit(submitted, state.overlay_framebuffer_generation);
    __atomic_add_fetch(&state.present_stats.queued_presents, 1ULL, __ATOMIC_RELAXED);
    return G2D_OK;
}

bool take_composed_damage(FbdevPresentRegions *update)
{
    if (graphics_gpu_live_paint_enabled()) return fbdev_take_present_regions(update);
    FbdevPresentUpdate legacy{};
    if (!fbdev_take_present_update(&legacy)) return false;
    *update = {legacy.generation, {}};
    const auto &rect = legacy.damage;
    if ((legacy.exact || legacy.complete) && rect.x1 < rect.x2 && rect.y1 < rect.y2)
        update->damage.add_exact({int32_t(rect.x1), int32_t(rect.y1), rect.x2 - rect.x1, rect.y2 - rect.y1});
    return true;
}

bool stage_composed_damage(const G2DSurfaceDesc &display, const FbdevPresentRegions &update)
{
    const auto &damage = update.damage;
    bool exact = damage.count && damage.count <= G2D_DISPLAY_MAX_REGIONS;
    for (uint32_t i = 0; exact && i < damage.count; ++i)
        exact = g2d_damage_valid(damage.regions[i], display);
    if (!exact)
    {
        // Unknown CPU damage cannot make the stale whole mirror authoritative.
        if (sht_img && !state.composed_resync_requested)
        {
            refresh_part_sheet(sht_img, 0, 0, display.width, display.height);
            state.composed_resync_requested = true;
        }
        return false;
    }
    state.composed_damage = damage;
    state.composed_damage_generation = update.generation;
    return true;
}

G2DStatus present_composed_overlay(const G2DSurfaceView &input, uint64_t framebuffer_generation,
                                   uint64_t overlay_generation, const gpu::DisplayPatch &panel)
{
    auto &patches = state.composed_damage;
    if (framebuffer_generation != state.framebuffer_generation && !patches.count)
    {
        FbdevPresentRegions update{};
        take_composed_damage(&update);
        if (!stage_composed_damage(input.desc, update)) return G2D_BUSY;
    }

    if (patches.count == 1 && patches.regions[0].x == 0 && patches.regions[0].y == 0 &&
        patches.regions[0].width == input.desc.width && patches.regions[0].height == input.desc.height)
    {
        // A full CPU publication has rebuilt the mirror. Rejoin the normal
        // damage path rather than adding a second GPU copy to every later frame.
        const uint64_t published = state.composed_damage_generation;
        g2d_surface_release(state.composed_surface);
        release_composed_patch_surfaces(0);
        state.composed_surface        = nullptr;
        state.overlay_output_valid    = false;
        patches = {};
        state.composed_resync_requested = false;
        const G2DStatus result = present_accelerated(input, overlay_generation != state.overlay_generation, panel);
        if (result == G2D_OK)
        {
            state.framebuffer_generation = published;
            state.overlay_generation     = overlay_generation;
        }
        return result;
    }

    G2DCommand commands[G2D_DISPLAY_MAX_REGIONS]{};
    if (patches.count)
    {
        // The display worker gets here only after previous patch users retire.
        const G2DStatus result = prepare_composed_patches(commands, state.composed_surface, input, patches);
        if (result != G2D_OK) return result;
    }

    state.overlay_framebuffer_generation =
        patches.count ? state.composed_damage_generation : framebuffer_generation;
    const bool retry_patches = patches.count && graphics_gpu_live_paint_enabled();
    bool       with_panel    = bool(panel);
    if (panel)
    {
        const G2DStatus result =
            submit_resident_overlay(state.composed_surface, input.desc, panel, patches, commands, patches.count,
                                    overlay_generation, &state.overlay_pending);
        if (result == G2D_NO_MEMORY && retry_patches)
        {
            with_panel = false;
            g2d_surface_release(state.overlay_output);
            state.overlay_output = nullptr;
            state.overlay_output_valid = false;
        }
        else if (result != G2D_OK)
            return result;
    }
    if (!with_panel && patches.count)
    {
        // Patch the retained scene before presenting it. The CPU mirror is
        // deliberately stale outside this damage, so never copy it wholesale.
        const G2DStatus result = g2d_submit_device_frame(commands, patches.count, nullptr, 0, &state.overlay_pending);
        if (result != G2D_OK) return result;
    }
    if (panel && retry_patches)
    {
        auto &retry = state.scene_patch_retry;
        if (with_panel)
        {
            for (uint32_t i = 0; i < patches.count; ++i)
                retry.commands[i] = commands[i];
            retry.count = patches.count;
            retry.previous_generation = state.framebuffer_generation;
        }
        else
            retry.phase = ScenePatchRetry::Present;
    }
    state.retain_overlay_merge       = with_panel && (!patches.count || retry_patches);
    state.overlay_present_generation = with_panel ? overlay_generation : 0;
    state.overlay_output_pending     = with_panel;
    patches                         = {};
    return queue_composed_overlay_present();
}

} // namespace

void graphics_gpu_frame_started(uint64_t now)
{
    if (graphics_gpu_is_worker())
    {
        frame_timing.begin(now);
        cursor_handoff.frame_started();
        state.direct_frame = {};
        state.direct_frame.started_ns = now;
        state.direct_frame.active = true;
    }
}

void graphics_gpu_frame_ready(const gpu::FrameTime &frame)
{
    if (!graphics_gpu_is_worker()) return;
    const auto direct = state.direct_frame;
    state.direct_frame = {};
    const bool presented = direct.active && direct.presented && direct.started_ns == frame.started_ns &&
                           frame.full && !frame.failed && state.output == Output::Accelerated &&
                           !state.pending && !state.overlay_pending;
    const uint64_t generation = presented ? direct.generation : fbdev_present_generation();
    auto timing = frame;
    timing.direct_present = presented;
    // finish_gpu already produced the canvas before native present started.
    // Do not charge the display wait to composition or replace its
    // completion timestamp with the later sheet bookkeeping callback.
    if (presented) timing.ready_ns = direct.submitted_ns;
    frame_timing.ready(timing, generation);
    cursor_handoff.frame_ready(generation, frame.full && !frame.failed);
    if (presented)
    {
        // A successful full scene begun after separation is already visible.
        // No unrelated overlay/log update should be needed to enable the plane.
        cursor_handoff.presented(generation);
        if (frame_timing.submit(direct.submitted_ns, generation))
            log_frame_complete(direct.completed_ns, G2D_OK, true);
    }
    else if (state.output == Output::None)
    {
        // No redirected display service owns this frame. sheet_present_frame
        // already copied its ready rectangles to the legacy firmware target.
        // Keep that synchronous completion distinct from native fence polling.
        frame_timing.submit(frame.ready_ns, generation);
        log_frame_complete(frame.ready_ns, G2D_OK, false);
    }
}

bool graphics_gpu_virgl_active()
{
    return graphics_gpu_is_worker() && state.output == Output::Accelerated && state.renderer == &state.virgl;
}

bool graphics_gpu_prefer_copy_groups()
{
    return graphics_gpu_is_worker() && state.output == Output::Accelerated && state.pci.vendor == 0x8086 &&
           state.pci.device == 0x1916;
}

bool graphics_gpu_nvidia_paint_enabled()
{
    return __atomic_load_n(&nvidia_paint_enabled, __ATOMIC_ACQUIRE);
}

bool graphics_gpu_live_paint_enabled()
{
    return __atomic_load_n(&live_paint_enabled, __ATOMIC_ACQUIRE);
}

bool graphics_gpu_peek_mask_enabled()
{
    return graphics_gpu_is_worker() && state.output == Output::Accelerated &&
           (g2d_driver_capabilities() & G2D_CAP_PEEK_MASK) &&
           (graphics_gpu_nvidia_paint_enabled() || state.pci.vendor == gpu::amd::kVendor ||
            gpu::intel_gen95(state.pci) != gpu::IntelGen95::None);
}

bool graphics_gpu_prefer_cpu_compose(uint64_t pixels)
{
    // Measured small-rectangle policy, owned by the same graphics worker as
    // state. In particular, pointer damage need not wait for a render readback.
    return graphics_gpu_is_worker() && state.output == Output::Accelerated &&
           (state.pci.vendor == 0x15ad || state.pci.vendor == 0x8086) &&
           pixels && pixels <= 16384;
}

bool graphics_gpu_present_stats(GraphicsGpuPresentStats *stats)
{
    if (!stats) return false;
    stats->full_copies      = __atomic_load_n(&state.present_stats.full_copies, __ATOMIC_RELAXED);
    stats->partial_copies   = __atomic_load_n(&state.present_stats.partial_copies, __ATOMIC_RELAXED);
    stats->copied_bytes     = __atomic_load_n(&state.present_stats.copied_bytes, __ATOMIC_RELAXED);
    stats->copy_time_ns     = __atomic_load_n(&state.present_stats.copy_time_ns, __ATOMIC_RELAXED);
    stats->queued_presents  = __atomic_load_n(&state.present_stats.queued_presents, __ATOMIC_RELAXED);
    stats->copy_failures    = __atomic_load_n(&state.present_stats.copy_failures, __ATOMIC_RELAXED);
    stats->map_failures     = __atomic_load_n(&state.present_stats.map_failures, __ATOMIC_RELAXED);
    stats->present_failures = __atomic_load_n(&state.present_stats.present_failures, __ATOMIC_RELAXED);
    stats->damage_fallbacks = __atomic_load_n(&state.present_stats.damage_fallbacks, __ATOMIC_RELAXED);
    return true;
}

uint32_t graphics_gpu_composed_format()
{
    if (!graphics_gpu_is_worker() || state.output != Output::Accelerated) return 0;
    if (!g2d_driver_capabilities()) return 0;
    G2DSurfaceDesc desc{};
    if (!state.surface || g2d_surface_describe(state.surface, &desc) != G2D_OK) return 0;
    if (desc.width != state.mirror.horizontal_resolution || desc.height != state.mirror.vertical_resolution)
        return 0;
    return desc.format == G2D_RGBA8888 || desc.format == G2D_BGRA8888 ? desc.format : 0;
}

bool graphics_gpu_can_present_composed()
{
    return graphics_gpu_composed_format() && !state.pending && !state.overlay_pending && !state.direct_output.present &&
           state.scene_patch_retry.phase == ScenePatchRetry::None;
}

GraphicsGpuComposedSceneState graphics_gpu_composed_scene_state()
{
    if (!graphics_gpu_is_worker() || state.output != Output::Accelerated || !state.composed_surface)
        return GraphicsGpuComposedSceneState::Unavailable;
    if (state.pending || state.overlay_pending || state.composed_full_active || state.direct_output.merge ||
        state.direct_output.ready || state.direct_output.present || state.scene_patch_retry.phase != ScenePatchRetry::None)
        return GraphicsGpuComposedSceneState::Busy;
    return graphics_gpu_composed_format() ? GraphicsGpuComposedSceneState::Ready
                                           : GraphicsGpuComposedSceneState::Unavailable;
}

bool graphics_gpu_begin_composed_update()
{
    if (!graphics_gpu_live_paint_enabled() || !(g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS) ||
        graphics_gpu_composed_scene_state() != GraphicsGpuComposedSceneState::Ready)
        return false;
    state.composed_update_active = true;
    return true;
}

bool graphics_gpu_begin_full_composition()
{
    // A VirGL window may request a full repaint only on its first buffer.
    // Build that scene on a separate canvas while an older scanout retires.
    // Otherwise later client-only damage can stay on the CPU mirror indefinitely.
    // The display worker still drains accepted fences before the new present.
    if (!graphics_gpu_composed_format() || (!graphics_gpu_live_paint_enabled() && state.renderer != &state.virgl) ||
        state.composed_full_active || state.composed_update_active || state.direct_output.present)
        return false;
    state.composed_full_generation = fbdev_present_generation();
    state.composed_full_active = true;
    return true;
}

void graphics_gpu_end_full_composition()
{
    state.composed_full_active = false;
}

G2DSurface *graphics_gpu_retain_composed_scene()
{
    if (!graphics_gpu_can_present_composed() || !state.composed_surface) return nullptr;
    g2d_surface_retain(state.composed_surface);
    return state.composed_surface;
}

void graphics_gpu_invalidate_composed_scene()
{
    if (!graphics_gpu_is_worker()) return;
    if (state.composed_update_active)
    {
        // The complete CPU mirror or a fresh native scene must replace any
        // partially updated resident pixels before display service resumes.
        state.cpu_rebuild_pending = true;
        state.cpu_rebuild_generation = fbdev_present_generation();
    }
    auto &direct = state.direct_output;
    if (direct.present)
    {
        g2d_fence_cancel(direct.present);
        g2d_fence_release(direct.present);
        graphics_perf_cancel(GFXPERF_PRESENT_FENCE, direct.performance);
    }
    g2d_fence_release(direct.merge);
    direct = {};
    state.overlay_output_valid = false;
    g2d_surface_release(state.composed_surface);
    release_composed_patch_surfaces(0);
    state.composed_surface = nullptr;
    state.composed_damage = {};
    state.scene_patch_retry = {};
    state.composed_resync_requested = false;
    state.composed_present_waiting = state.composed_update_active = false;
    state.composed_full_active = false;
    state.accelerated_copy_valid = false;
}

G2DStatus graphics_gpu_present_composed(G2DSurface *surface, const G2DRect *damage, uint32_t count)
{
    if (!surface) return G2D_INVALID;
    if (!graphics_gpu_is_worker()) return G2D_BAD_CONTEXT;
    state.composed_present_waiting = false;
    if (state.output != Output::Accelerated || !g2d_driver_capabilities()) return G2D_DEVICE_LOST;
    if (state.pending || state.overlay_pending || state.scene_patch_retry.phase != ScenePatchRetry::None)
    {
        state.composed_present_waiting = true;
        return G2D_BUSY;
    }
    const uint32_t format = graphics_gpu_composed_format();
    if (!format) return G2D_UNSUPPORTED;
    G2DSurfaceDesc desc{};
    if (g2d_surface_describe(surface, &desc) != G2D_OK || desc.width != state.mirror.horizontal_resolution ||
        desc.height != state.mirror.vertical_resolution || desc.format != format)
        return G2D_UNSUPPORTED;

    auto &decoration = state.direct_output;
    // A partial sheet update cannot consume an unrelated CPU publication.
    const bool partial_update = state.composed_update_active;
    uint64_t framebuffer_generation = partial_update ? state.framebuffer_generation
        : state.composed_full_active ? state.composed_full_generation : fbdev_present_generation();
    const auto panel = display_overlay(desc);
    const uint64_t overlay_generation = panel ? serial_overlay_present_generation() : 0;
    const auto prepare = [&]() -> G2DStatus {
        if (decoration.merge)
        {
            const G2DStatus status = g2d_fence_poll(decoration.merge);
            if (status == G2D_PENDING) return status;
            g2d_fence_release(decoration.merge);
            decoration.merge = nullptr;
            if (status != G2D_OK)
            {
                state.overlay_output_valid = false;
                // Device storage is allocated when the queued merge runs.
                // The clean scene can still be displayed if the panel ran out.
                return status == G2D_NO_MEMORY ? G2D_OK : status;
            }
            decoration.ready = true;
        }
        if (!panel || decoration.ready) return G2D_OK;
        const auto areas = g2d_display_damage(desc, damage, count);
        const G2DStatus status =
            submit_resident_overlay(surface, desc, panel, areas, nullptr, 0, overlay_generation, &decoration.merge);
        // The panel is optional. If admission could not allocate its work,
        // display the completed scene and let the panel service retry later.
        if (status == G2D_NO_MEMORY) return G2D_OK;
        if (status != G2D_OK) return status;
        decoration.framebuffer_generation = framebuffer_generation;
        decoration.overlay_generation     = overlay_generation;
        return G2D_PENDING;
    };
    G2DStatus result = decoration.present ? G2D_OK : prepare();
    // Recheck visibility on every retry, including after an async merge. A
    // permission dialog that opened during the merge must see the clean scene.
    bool decorated = decoration.ready && panel && !graphics_permissions_active();
    if (decoration.ready) framebuffer_generation = decoration.framebuffer_generation;
    uint64_t submitted_ns = state.direct_frame.active ? gpu_now_ns() : 0;
    // Keep the counter sampled before submission. A queued present can
    // finish on the executor before the display worker polls its fence.
    const bool observe_partial =
        state.pci.vendor == 0x1af4 && decorated && result == G2D_OK && !state.overlay_partial_announced;
    if (observe_partial && !decoration.present)
        decoration.partial_pixels_before = state.virgl.partial_scanout_pixels();
    const uint64_t before = decoration.partial_pixels_before;
    if (result == G2D_OK)
    {
        GraphicsPerfStamp performance{};
        if (decoration.present)
        {
            const bool hide_panel = decoration.queued_with_panel && !decorated;
            if (hide_panel) g2d_fence_cancel(decoration.present);
            result = g2d_fence_poll(decoration.present);
            if (result != G2D_PENDING)
            {
                g2d_fence_release(decoration.present);
                decoration.present = nullptr;
                performance = decoration.performance;
                submitted_ns = decoration.submitted_ns;
                framebuffer_generation = decoration.framebuffer_generation;
                decorated = decoration.queued_with_panel;
                // If cancellation lost to scanout, the clean scene still
                // needs its own successful output before this frame completes.
                if (hide_panel && (result == G2D_CANCELLED || result == G2D_OK)) result = G2D_BUSY;
            }
        }
        else
        {
            performance = graphics_perf_begin(GFXPERF_PRESENT_FENCE);
            G2DSurface *const target = decorated ? state.overlay_output : surface;
            result = g2d_present_surface(target);
            G2DQueueStats queue{};
            if (result == G2D_BUSY && (graphics_gpu_live_paint_enabled() || graphics_gpu_virgl_active()) &&
                g2d_queue_stats(&queue) == G2D_OK && queue.queued_batches)
            {
                // VirGL commands can keep the queue busy even with live paint
                // disabled. Queue one completed scene ahead of later work,
                // retaining the immediate path whenever the executor is idle.
                const auto queued = g2d_submit_present(target, nullptr, 0, &decoration.present);
                if (queued == G2D_OK)
                {
                    decoration.framebuffer_generation = framebuffer_generation;
                    decoration.submitted_ns = submitted_ns;
                    decoration.performance = performance;
                    decoration.queued_with_panel = decorated;
                    __atomic_add_fetch(&state.present_stats.queued_presents, 1ULL, __ATOMIC_RELAXED);
                    result = G2D_PENDING;
                }
                else if (queued != G2D_NO_MEMORY)
                    result = queued;
            }
        }
        if (!decoration.present)
        {
            if (result == G2D_BUSY || result == G2D_PENDING)
                graphics_perf_cancel(GFXPERF_PRESENT_FENCE, performance);
            else
            {
                if (result == G2D_OK) graphics_perf_composed_present(performance);
                graphics_perf_end(GFXPERF_PRESENT_FENCE, performance, 0, result == G2D_OK);
            }
        }
    }
    state.composed_present_waiting = result == G2D_BUSY || result == G2D_PENDING;
    if (state.composed_present_waiting) return result;
    const uint64_t painted_generation = decoration.overlay_generation;
    decoration = {};
    state.overlay_output_valid = result == G2D_OK && decorated;
    if (result == G2D_OK)
    {
        if (state.direct_frame.active)
        {
            state.direct_frame.submitted_ns = submitted_ns;
            state.direct_frame.completed_ns = gpu_now_ns();
            state.direct_frame.generation = framebuffer_generation;
            state.direct_frame.presented = true;
        }
        g2d_surface_retain(surface);
        g2d_surface_release(state.composed_surface);
        state.composed_surface        = surface;
        state.composed_update_active = false;
        state.cpu_rebuild_pending = false;
        if (!partial_update)
        {
            state.composed_damage = {};
            state.composed_resync_requested = false;
            // A later CPU publication may have arrived while decorating.
            if (fbdev_present_generation() == framebuffer_generation)
            {
                if (state.composed_full_active)
                {
                    // The producer may publish between the generation read
                    // and taking the damage lock. Keep its newer work.
                    FbdevPresentRegions update{};
                    if (take_composed_damage(&update) && update.generation != framebuffer_generation)
                        stage_composed_damage(desc, update);
                }
                else
                {
                    FbdevDamageRect old_damage{};
                    fbdev_take_present_damage(&old_damage);
                }
            }
        }
        state.framebuffer_generation = framebuffer_generation;
        state.overlay_generation = decorated ? painted_generation : 0;
        state.accelerated_copy_valid = false;
        state.cpu_visible            = true;
        ++state.frames;
        cursor_handoff.presented(state.framebuffer_generation);
        if (state.pci.vendor == gpu::nvidia::kVendor) announce_restored_frame();
        if (observe_partial)
        {
            const uint64_t copied = state.virgl.partial_scanout_pixels() - before;
            if (copied)
            {
                state.overlay_partial_announced = true;
                write_serial_fmt("gpu virgl: retained overlay partial scanout pixels=%llu display=%ux%u\n",
                                 (unsigned long long)copied, desc.width, desc.height);
            }
        }
        if (!state.composed_announced)
        {
            state.composed_announced = true;
            write_serial_fmt("gpu desktop: native composed frame visible width=%u height=%u\n",
                             state.mirror.horizontal_resolution, state.mirror.vertical_resolution);
        }
    }
    else if (result == G2D_DEVICE_LOST || result == G2D_TIMED_OUT)
    {
        state.accelerated_copy_valid = false;
        state.output                 = Output::Recovering;
    }
    return result;
}

bool graphics_gpu_restore_composed_scene()
{
    if (!graphics_gpu_is_worker() || state.output != Output::Accelerated || !state.composed_surface) return false;
    state.overlay_generation = ~uint64_t(0);
    return true;
}

void graphics_gpu_initialize(const FrameBufferConfig &framebuffer)
{
    if (!graphics_gpu_is_worker() || state.selected) return;
    if (!fbdev_ready())
    {
        write_serial_string("gpu desktop: selection skipped reason=fbdev-not-ready\n");
        return;
    }
    state.firmware = &framebuffer;
    if (!gpu_boot_display_ready())
    {
        static bool reported;
        if (!reported) write_serial_string("gpu desktop: selection waiting reason=boot-display-not-ready\n");
        reported = true;
        return;
    }
    state.selected = true;
    const BackendPolicy policy = configured_backend();
    if (policy == BackendPolicy::Cpu) return;
    const uint64_t capabilities = g2d_driver_capabilities();
    if (capabilities)
    {
        write_serial_fmt("gpu desktop: selection skipped reason=existing-driver caps=%llx\n", capabilities);
        return;
    }
    if (policy == BackendPolicy::NvidiaGsp || policy == BackendPolicy::NvidiaOpen)
    {
        const uint64_t address = framebuffer.frame_buffer
            ? uint64_t(virt_to_phys(uint64_t(framebuffer.frame_buffer))) : 0;
        const bool render = policy == BackendPolicy::NvidiaOpen;
        if (gpu::nvidia::start_nvidia(framebuffer, address, render) && render)
            state.nvidia_stage = NvidiaStage::Starting;
        return;
    }
    if (policy == BackendPolicy::AmdGfx9Probe || policy == BackendPolicy::AmdVegaMec ||
        policy == BackendPolicy::AmdVega10)
    {
        const uint64_t address = framebuffer.frame_buffer
            ? uint64_t(virt_to_phys(uint64_t(framebuffer.frame_buffer))) : 0;
        using Mode = gpu::amd::VegaMode;
        const Mode mode = policy == BackendPolicy::AmdVega10 ? Mode::Desktop
                            : policy == BackendPolicy::AmdVegaMec ? Mode::Compute : Mode::Copy;
        state.vega_display_pending = gpu::amd::start_vega_probe(framebuffer, address, mode) && mode == Mode::Desktop;
        return;
    }
    GpuPciDevice pci{};
    const bool gen95 = policy == BackendPolicy::IntelGen95;
    if (gen95)
    {
        // The explicit profile owns only its matching renderer. The Intel
        // display configuration must separately verify the firmware aperture.
        if (!select_intel_gen95(pci)) return;
    }
    else
    {
        // Automatic selection still requires one known primary adapter.
        GpuPciDevice second{};
        const G2DStatus pci_status = gpu_pci_device(0, &pci);
        if (pci_status != G2D_OK)
        {
            write_serial_fmt("gpu desktop: selection skipped reason=no-primary-device status=%d\n", int(pci_status));
            return;
        }
        write_serial_fmt("gpu desktop: primary vendor=%x device=%x\n", pci.vendor, pci.device);
        if (gpu_pci_device(1, &second) == G2D_OK)
        {
            write_serial_fmt("gpu desktop: selection skipped reason=multiple-devices secondary=%x:%x\n",
                             second.vendor, second.device);
            return;
        }
    }
    const bool gen9 = gen95 || gpu::SkylakeGpu::supports(pci);
    if (!((pci.vendor == 0x1af4 && pci.device == 0x1050) || (pci.vendor == 0x15ad && pci.device == 0x0405) ||
          gpu::HaswellGpu::supports(pci) || gen9))
    {
        write_serial_string("gpu desktop: selection skipped reason=unsupported-device\n");
        return;
    }
    const uint64_t bytes = uint64_t(framebuffer.pixels_per_scan_line) * framebuffer.vertical_resolution * 4;
    if (!framebuffer.horizontal_resolution || !framebuffer.vertical_resolution ||
        framebuffer.pixels_per_scan_line < framebuffer.horizontal_resolution || bytes > 64U * 1024 * 1024 ||
        uint64_t(framebuffer.horizontal_resolution) * framebuffer.vertical_resolution > 8U * 1024 * 1024)
    {
        write_serial_fmt("gpu desktop: selection skipped reason=framebuffer-layout size=%ux%u pitch=%u\n",
                         framebuffer.horizontal_resolution, framebuffer.vertical_resolution,
                         framebuffer.pixels_per_scan_line);
        return;
    }
    state.pci = pci;
    if (!prepare_display_mirror(framebuffer, bytes)) return;
    if (gen95)
    {
        state.renderer = &state.skylake;
        state.output = Output::FirmwareCpu;
        start_intel_gen95_preparation(true);
        return;
    }
    const G2DSurfaceDesc desc = mirror_view().desc;
    G2DStatus result;
    const auto step = [](const char *phase, G2DStatus status) {
        write_serial_fmt("gpu desktop: init step=%s status=%d\n", phase, int(status));
        return status;
    };
    bool firmware_render = false;
    bool intel_scanout = false;
    if (pci.vendor == 0x1af4)
    {
        state.renderer = &state.virgl;
        result         = step("virgl-initialize", state.virgl.initialize(pci));
        if (result == G2D_OK)
            result = step("display-configure", state.virgl.configure_display(desc.width, desc.height));
        if (result == G2D_OK) result = step("driver-register", state.virgl.install());
        if (result == G2D_OK) state.registered = true;
        if (result == G2D_OK) result = step("display-register", state.virgl.install_display());
    }
    else if (gen9)
    {
        state.renderer = &state.skylake;
        const uint64_t physical = uint64_t(virt_to_phys(uint64_t(framebuffer.frame_buffer)));
        const auto surface = mirror_view().desc;
        const IntelStartup startup = initialize_intel_output(state.skylake, surface, physical, "skylake-initialize",
                                                              state.skylake.initialize(pci));
        result           = startup.status;
        state.registered = startup.registered;
        firmware_render  = startup.firmware_display;
        intel_scanout    = !firmware_render;
    }
    else if (pci.vendor == 0x8086)
    {
        state.renderer = &state.haswell;
        // The boot FrameBufferConfig uses the permanent HHDM aperture alias.
        // Compare its physical BAR offset with the live hardware surface, not
        // PRI_SURF (whose MMIO read has a documented flip-reverting side effect).
        const uint64_t physical = uint64_t(virt_to_phys(uint64_t(framebuffer.frame_buffer)));
        const auto surface = mirror_view().desc;
        const IntelStartup startup = initialize_intel_output(state.haswell, surface, physical, "haswell-initialize",
                                                              state.haswell.initialize(pci));
        result           = startup.status;
        state.registered = startup.registered;
        firmware_render  = startup.firmware_display;
    }
    else
    {
        state.renderer = &state.vmware;
        result         = step("vmware-initialize", state.vmware.initialize(pci, desc.width, desc.height));
        if (result == G2D_OK) result = step("driver-register", state.vmware.install());
        if (result == G2D_OK) state.registered = true;
        if (result == G2D_OK) result = step("display-register", state.vmware.install_display());
    }
    write_serial_fmt("gpu desktop: initialize vendor=%x device=%x status=%d\n", pci.vendor, pci.device, int(result));
    if (result == G2D_OK)
    {
        state.output = firmware_render ? Output::FirmwareRender : Output::Accelerated;
        if (pci.vendor == 0x1af4 || pci.vendor == 0x15ad)
            state.restart_mode = DisplayState::RestartMode::Runtime;
        cursor_handoff.allow(intel_scanout);
    }
    else if (state.registered)
        begin_recovery();
    else
    {
        const G2DStatus stopped = pci.vendor == 0x1af4             ? state.virgl.stop()
                                  : gen9                         ? state.skylake.stop()
                                  : pci.vendor == 0x8086           ? state.haswell.stop()
                                                                   : state.vmware.stop();
        if (stopped == G2D_OK) state.renderer_stopped = true;
        finish_failed_initialization(stopped, pci.vendor == 0x1af4 && result == G2D_TIMED_OUT &&
                                                  state.virgl.startup_display_query_timed_out());
    }
}

static GraphicsCursorObservation cursor_observation;

GraphicsCursorObservation graphics_gpu_cursor_observation()
{
    return cursor_observation;
}

void graphics_gpu_cursor_update()
{
    if (!graphics_gpu_is_input_worker()) return;
    cursor_observation = {};
    const uint64_t software_epoch = cursor_handoff.software_epoch();
    const bool native = cursor_handoff.allowed() && state.skylake.cursor_available() && !state.cursor_failed;
    if (!native)
    {
        if (state.cursor_separated)
        {
            // The device executor can close concurrently. No sheet locks are
            // held while withdrawing cursor leases or waiting for retirement.
            if (state.skylake.stop_cursor() != G2D_OK || !sheet_set_cursor_separate(false)) return;
            state.cursor_separated = false;
            cursor_handoff.separate(false);
            if (sht_img) refresh_sheet(sht_img);
            write_serial_fmt("gpu skylake cursor: software scene restored\n");
        }
        if (software_epoch) cursor_handoff.acknowledge_software(software_epoch);
        return;
    }
    static SheetCursorSnapshot snapshot;
    if (!sheet_cursor_snapshot(&snapshot))
    {
        if (state.cursor_separated) state.cursor_failed = true;
        return;
    }
    // Validate/cache pixels while the native plane remains hidden. This cannot
    // submit RCS/BCS work, block on a primary flip, allocate, or call VFS.
    const bool visible = cursor_handoff.visible();
    const uint64_t cursor_began = gpu_now_ns();
    G2DStatus result = state.skylake.update_cursor(snapshot.rgba, snapshot.width, snapshot.height,
                                                  snapshot.x, snapshot.y, visible);
    cursor_observation = {cursor_began, gpu_now_ns(), int32_t(result), true, visible};
    if (result == G2D_BUSY) return;
    if (result != G2D_OK)
    {
        state.cursor_failed = true;
        write_serial_fmt("gpu skylake cursor: update rejected status=%d; restoring software cursor\n", int(result));
        return;
    }
    if (!state.cursor_separated && cursor_handoff.has_frame() && sht_img && sheet_set_cursor_separate(true))
    {
        state.cursor_separated = true;
        cursor_handoff.separate(true);
        refresh_sheet(sht_img);
    }
    if (cursor_handoff.visible() && !state.cursor_announced)
    {
        state.cursor_announced = true;
        write_serial_fmt("gpu skylake cursor: independent plane visible; motion bypasses scene queue\n");
    }
}

void graphics_gpu_service(bool full_desktop_scene_pending)
{
    if (!graphics_gpu_is_worker()) return;
    graphics_diagnostics_start();
    if (!state.selected && state.firmware) graphics_gpu_initialize(*state.firmware);
    if (state.nvidia_stage != NvidiaStage::Inactive) service_nvidia_display();
    if (state.vega_display_pending) service_vega_display();
    if (!graphics_perf_enabled() && frame_timing.idle(gpu_now_ns(), 500000000ULL)) report_frame_timing();
    if (state.output != Output::Accelerated) cursor_handoff.allow(false);
    if (state.output == Output::None || state.output == Output::Lost) return;
    auto &retry = state.scene_patch_retry;
    const bool retrying_scene = retry.phase != ScenePatchRetry::None;
    if (state.overlay_pending || (retrying_scene && !state.pending))
    {
        const G2DStatus result = queue_composed_overlay_present();
        if (result != G2D_OK)
        {
            if (result == G2D_DEVICE_LOST || result == G2D_TIMED_OUT ||
                (retrying_scene && result != G2D_BUSY && result != G2D_NO_MEMORY))
            {
                g2d_fence_release(state.overlay_pending);
                state.overlay_pending = nullptr;
                state.overlay_output_pending = false;
                state.retain_overlay_merge = false;
                retry = {};
                state.output = Output::Recovering;
            }
            return;
        }
    }
    // A pending presentation owns this version until the queue retires it.
    if (state.pending)
    {
        const G2DStatus result = g2d_fence_poll(state.pending);
        if (result == G2D_PENDING) return;
        const bool scanout_busy = result == G2D_BUSY && graphics_gpu_live_paint_enabled();
        bool panel_out_of_memory = false;
        if (G2DFence *merge = state.pending_overlay_merge)
        {
            panel_out_of_memory = result == G2D_DEPENDENCY_FAILED && g2d_fence_poll(merge) == G2D_NO_MEMORY;
            g2d_fence_release(merge);
            state.pending_overlay_merge = nullptr;
        }
        log_frame_complete(gpu_now_ns(), panel_out_of_memory ? G2D_NO_MEMORY : result, true);
        if (scanout_busy)
            graphics_perf_cancel(GFXPERF_PRESENT_FENCE, state.pending_performance);
        else
            graphics_perf_end(GFXPERF_PRESENT_FENCE, state.pending_performance, 0, result == G2D_OK);
        state.pending_performance = {};
        g2d_fence_release(state.pending);
        state.pending = nullptr;
        // The scene patches have retired. A busy scanout only needs another
        // clean display submission, even if the panel still lacks VRAM.
        if (scanout_busy && retry.phase == ScenePatchRetry::Present) return;
        if (scanout_busy || panel_out_of_memory)
        {
            // No scanout was confirmed. Keep the resident scene, including
            // patches already merged, and retry with the current damage and panel.
            if (panel_out_of_memory) state.overlay_output_valid = false;
            state.overlay_generation = ~uint64_t(0);
            if (panel_out_of_memory && retry.count && g2d_driver_capabilities())
            {
                // The failed batch left the old scene intact. Keep its
                // generation and make any old decorated output reclaimable
                // before resubmitting the captured patches.
                g2d_surface_release(state.overlay_output);
                state.overlay_output = nullptr;
                state.framebuffer_generation = retry.previous_generation;
                retry.phase = ScenePatchRetry::Render;
                return;
            }
        }
        else if (result != G2D_OK)
        {
            __atomic_add_fetch(&state.present_stats.present_failures, 1ULL, __ATOMIC_RELAXED);
            state.accelerated_copy_valid = false;
            state.output                 = Output::Recovering;
        }
        else
        {
            ++state.frames;
            cursor_handoff.presented(state.framebuffer_generation);
            announce_restored_frame();
            if (!state.announced)
            {
                state.announced = true;
                write_serial_fmt("gpu desktop: native frame visible width=%u height=%u\n",
                                 state.mirror.horizontal_resolution, state.mirror.vertical_resolution);
            }
        }
        retry.count = 0;
        retry.phase = ScenePatchRetry::None;
    }
    if ((state.output == Output::Accelerated || state.output == Output::FirmwareRender) &&
        !g2d_driver_capabilities())
        state.output = Output::Recovering;
    // Drain accepted fences above. The sheet worker owns display publication
    // until its resident updates and any pending presentation retry finish.
    if (state.output == Output::Accelerated &&
        (state.composed_present_waiting || state.composed_update_active || state.composed_full_active))
        return;
    const uint64_t now = gpu_now_ns();
    if (now - state.last_attempt < 16666666ULL) return;
    state.last_attempt = now;
    if (state.output == Output::Recovering)
    {
        if (state.composed_surface)
        {
            state.cpu_rebuild_pending    = true;
            state.cpu_rebuild_generation = fbdev_present_generation();
            if (sht_img)
                refresh_part_sheet(sht_img, 0, 0, state.mirror.horizontal_resolution,
                                   state.mirror.vertical_resolution);
            write_serial_fmt("gpu desktop: CPU recovery awaiting complete scene\n");
        }
        graphics_gpu_invalidate_composed_scene();
        begin_recovery();
        if (state.output == Output::Recovering || state.output == Output::Lost) return;
    }
    if (state.output == Output::VirtioCpu || state.output == Output::VirtioRestarting ||
        state.output == Output::VmwareCpu || state.output == Output::VmwareRestarting)
    {
        restart_acceleration(now);
        if (state.output == Output::VirtioRestarting || state.output == Output::VmwareRestarting ||
            state.output == Output::Recovering || state.output == Output::Lost)
            return;
    }
    if (state.output == Output::FirmwareCpu && state.pci.vendor == gpu::nvidia::kVendor)
        schedule_nvidia_restart(now);
    if (state.output == Output::FirmwareCpu && state.pci.vendor == 0x8086)
    {
        service_intel_gen95_display(now);
        if (state.output != Output::FirmwareCpu) return;
    }
    if (state.output == Output::FirmwareCpu && state.pci.vendor == gpu::amd::kVendor)
    {
        service_vega_restart(now);
        if (state.output != Output::FirmwareCpu) return;
    }
    uint64_t       framebuffer_generation = fbdev_present_generation();
    if (state.cpu_rebuild_pending)
    {
        FbdevPresentUpdate update{};
        if (!fbdev_take_present_update(&update) || update.generation == state.cpu_rebuild_generation ||
            !update.exact || !update.complete || update.damage.x1 || update.damage.y1 ||
            update.damage.x2 != state.mirror.horizontal_resolution ||
            update.damage.y2 != state.mirror.vertical_resolution)
            return;
        // Consume the generation captured with the complete publication. A
        // concurrent writer may already have advanced the separate counter.
        framebuffer_generation   = update.generation;
        state.cpu_rebuild_pending = false;
    }
    const G2DSurfaceView input = mirror_view();
    const auto panel = display_overlay(input.desc);
    // Zero denotes clean output. Visibility can change without a new serial record.
    const uint64_t overlay_generation = panel ? serial_overlay_present_generation() : 0;
    if (state.frames && framebuffer_generation == state.framebuffer_generation &&
        overlay_generation == state.overlay_generation)
        return;
    // Updating the visible panel separately can put another copy and present
    // ahead of a full scene that will already draw it. Retire accepted work
    // above and reserve this slot only for a revision of the displayed panel.
    if (full_desktop_scene_pending && state.output == Output::Accelerated && state.pci.vendor == 0x15ad &&
        state.composed_surface && panel && state.overlay_output_valid && state.overlay_generation &&
        !state.composed_damage.count &&
        framebuffer_generation == state.framebuffer_generation)
        return;
    if (state.output == Output::Accelerated)
    {
        if (state.composed_surface)
        {
            const G2DStatus result = present_composed_overlay(input, framebuffer_generation, overlay_generation, panel);
            if (result == G2D_DEVICE_LOST || result == G2D_TIMED_OUT) state.output = Output::Recovering;
            return; // This path publishes the generations captured by its accepted work.
        }
        const G2DStatus result = present_accelerated(input, overlay_generation != state.overlay_generation, panel);
        if (state.pci.vendor == gpu::nvidia::kVendor && (result == G2D_DEVICE_LOST || result == G2D_TIMED_OUT))
            state.output = Output::Recovering;
        if (result != G2D_OK) return;
    }
    else
    {
        const uint64_t cpu_present_started_ns = gpu_now_ns();
        G2DStatus result;
        FbdevDamageRect fb_damage{};
        const bool     overlay_changed = overlay_generation != state.overlay_generation;
        // A partial fbdev publication can follow the complete scene rebuild.
        // Publish the whole CPU frame before the native renderer can restart.
        const bool     native_rebuild = state.output == Output::FirmwareCpu && !state.cpu_visible &&
                                        (state.gen95.firmware_binding_ready || state.pci.vendor == gpu::nvidia::kVendor ||
                                         state.pci.vendor == gpu::amd::kVendor);
        const bool     full_cpu_present = !state.frames || overlay_changed || native_rebuild;
        bool           have_fb_damage   = false;
        if (state.output == Output::VmwareCpu || state.output == Output::FirmwareCpu ||
            state.output == Output::FirmwareRender)
            have_fb_damage = fbdev_take_present_damage(&fb_damage);
        if (state.output == Output::VirtioCpu)
        {
            result = state.virtio_cpu.upload(state.cpu_scanout, input, panel ? &panel : nullptr);
            if (result == G2D_OK) result = state.virtio_cpu.present(state.cpu_scanout);
        }
        else if (state.output == Output::FirmwareCpu || state.output == Output::FirmwareRender)
        {
            const bool fb_changed = framebuffer_generation != state.framebuffer_generation;
            const FbdevDamageRect *damage = !full_cpu_present && fb_changed && have_fb_damage ? &fb_damage : nullptr;
            if (!full_cpu_present && fb_changed && !have_fb_damage)
                __atomic_add_fetch(&state.present_stats.damage_fallbacks, 1ULL, __ATOMIC_RELAXED);
            result = present_firmware(input, damage, panel);
        }
        else
        {
            G2DRect damage{};
            const G2DRect *damage_ptr = nullptr;
            if (!full_cpu_present && framebuffer_generation != state.framebuffer_generation && have_fb_damage)
            {
                damage = {int32_t(fb_damage.x1), int32_t(fb_damage.y1), fb_damage.x2 - fb_damage.x1,
                          fb_damage.y2 - fb_damage.y1};
                damage_ptr = &damage;
            }
            result = state.vmware_cpu.present_cpu(input, damage_ptr, panel ? &panel : nullptr);
        }
        if (result != G2D_OK)
        {
            if (result == G2D_BUSY && state.output == Output::FirmwareCpu &&
                (state.gen95.firmware_binding_ready || state.pci.vendor == gpu::nvidia::kVendor ||
                 state.pci.vendor == gpu::amd::kVendor))
            {
                // This attempt consumed its damage record. Force the next
                // usable binding to publish the full mirror, including newer writes.
                state.cpu_visible = false;
                if (state.gen95.firmware_binding_ready) state.retry_after = 0;
                return;
            }
            if (state.output == Output::FirmwareRender)
            {
                begin_recovery();
                return;
            }
            state.output = Output::Lost;
            write_serial_fmt("gpu desktop: CPU display lost status=%d; resources retained\n", int(result));
            return;
        }
        frame_timing.submit(cpu_present_started_ns, framebuffer_generation);
        log_frame_complete(gpu_now_ns(), G2D_OK, false);
        ++state.frames;
        if (!state.cpu_visible)
        {
            if (state.output == Output::FirmwareRender)
                write_serial_fmt("gpu desktop: GPU rendering with firmware display visible "
                                 "width=%u height=%u caps=%llx\n",
                                 state.mirror.horizontal_resolution, state.mirror.vertical_resolution,
                                 g2d_driver_capabilities());
            else
                write_serial_fmt("gpu desktop: CPU recovery frame visible width=%u height=%u\n",
                                 state.mirror.horizontal_resolution, state.mirror.vertical_resolution);
        }
        state.cpu_visible = true;
    }
    state.framebuffer_generation = framebuffer_generation;
    state.overlay_generation     = overlay_generation;
}
