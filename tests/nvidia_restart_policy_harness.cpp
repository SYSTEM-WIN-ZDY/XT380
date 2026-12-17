#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include <graphics/accel2d_display.h>
#include <graphics/accel2d_queue.h>
#include <graphics/gpu_platform.h>
#include <efi/fbc.h>

#include "../kmod/gpu/nvidia/boot.h"
#include "../kmod/gpu/nvidia/probe.h"

#include "output.inc"

namespace {
uint64_t now;
unsigned driver_calls, display_calls, retire_calls, unregister_calls, cpu_starts, launch_calls;
unsigned mirror_calls, refresh_calls, reports;
char registration_line[128];
G2DStatus startup, driver, display, retirement, restart_result;
bool mirror_ready, has_scanout, channels_retired, joint_admission;
constexpr uint32_t width = 1024, height = 768, pitch = width + 16;
constexpr uint64_t first_delay = 2000000000ULL;
const FrameBufferConfig firmware{nullptr, pitch, width, height, kBGRR};

class Cursor
{
public:
    bool allowed{};

    void allow(bool value) { allowed = value; }
};

class ForeignRenderer
{
public:
    G2DStatus stop() { assert(false); return G2D_INVALID; }
};

struct
{
    NvidiaStage nvidia_stage;
    uint64_t nvidia_registration_started;
    bool nvidia_has_scanout;
    Output output;
    GpuPciDevice pci;
    const FrameBufferConfig *firmware;
    FrameBufferConfig mirror;
    void *renderer;
    ForeignRenderer virgl, skylake, haswell, vmware;
    bool registered, renderer_stopped, cpu_visible, cpu_rebuild_pending;
    bool announced, composed_announced, restored_frame_pending, accelerated_copy_valid;
    uint32_t restart_attempts;
    uint64_t retry_after, framebuffer_generation, overlay_generation;
} state;

bool nvidia_paint_enabled, live_paint_enabled;
const void *sht_img = &firmware;
Cursor cursor_handoff;

} // namespace

namespace gpu::nvidia {
class NvidiaCopyBackend
{
public:
    bool can_restart() const { return retired(); }
    bool retired() const
    {
        assert(restart_result != G2D_PENDING || state.nvidia_stage != NvidiaStage::Restarting);
        return channels_retired;
    }
    bool native_display() const { return true; }
    G2DStatus install()
    {
        assert(!state.registered && state.output == Output::FirmwareCpu);
        assert(state.nvidia_stage == NvidiaStage::Registering);
        ++driver_calls;
        return driver;
    }
    G2DStatus install_display()
    {
        assert(state.registered && state.output == Output::FirmwareRender && has_scanout);
        ++display_calls;
        return display;
    }
    BootResult stop()
    {
        assert(state.nvidia_stage == NvidiaStage::Inactive);
        ++retire_calls;
        channels_retired = retirement == G2D_OK;
        return {"retire", retirement};
    }
};

static NvidiaCopyBackend backend;

G2DStatus take_renderer(ReadyRenderer &ready)
{
    if (startup == G2D_OK)
    {
        ready.pci.vendor = kVendor;
        ready.pci.device = 0x2d59;
        ready.pci.bus = 1;
        ready.renderer = &backend;
        ready.has_scanout = has_scanout;
    }
    return startup;
}

bool start_display_restart()
{
    assert(state.output == Output::FirmwareCpu && state.cpu_visible && !state.cpu_rebuild_pending);
    assert(!state.registered && state.renderer_stopped && backend.can_restart());
    ++launch_calls;
    channels_retired = false;
    return true;
}

G2DStatus display_restart_status() { return restart_result; }
} // namespace gpu::nvidia

namespace gpu::amd {
constexpr uint16_t kVendor = 0x1002;
struct VegaBackend
{
    struct Result { G2DStatus status; };
    Result stop() { assert(false); return {G2D_INVALID}; }
};
} // namespace gpu::amd

uint64_t g2d_driver_capabilities()
{
    return joint_admission && state.registered && has_scanout ? G2D_CAP_PRESENT_REGIONS : 0;
}

namespace {
uint64_t gpu_now_ns() { return now; }
template <class... Args> void write_serial_fmt(const char *format, Args... args)
{
    if (std::strstr(format, "stage=driver-register"))
        std::snprintf(registration_line, sizeof(registration_line), format, args...);
}
void graphics_diagnostics_printf(const char *, ...) {}

bool prepare_display_mirror(const FrameBufferConfig &framebuffer, uint64_t bytes)
{
    assert(&framebuffer == &firmware && bytes == uint64_t(pitch) * height * 4);
    ++mirror_calls;
    if (mirror_ready) state.mirror = framebuffer;
    return mirror_ready;
}

void graphics_perf_set_renderer(uint32_t vendor, uint32_t device)
{
    assert(state.registered && state.output == Output::FirmwareRender);
    assert(vendor == gpu::nvidia::kVendor && device == 0x2d59);
    ++reports;
}

void refresh_part_sheet(const void *sheet, uint32_t x, uint32_t y, uint32_t x2, uint32_t y2)
{
    assert(sheet == sht_img && !x && !y && x2 == width && y2 == height);
    assert(state.output == Output::Accelerated && nvidia_paint_enabled && live_paint_enabled);
    ++refresh_calls;
}

G2DStatus g2d_unregister_driver(void *renderer)
{
    assert(state.registered && renderer == &gpu::nvidia::backend);
    ++unregister_calls;
    return gpu::nvidia::backend.stop().status;
}

G2DStatus start_cpu_output()
{
    assert(state.renderer_stopped && !state.registered);
    assert(!cursor_handoff.allowed && !nvidia_paint_enabled && !live_paint_enabled);
    ++cpu_starts;
    state.output = Output::FirmwareCpu;
    state.cpu_visible = false;
    state.retry_after = 0;
    return G2D_OK;
}

#include "nvidia_restart.inc"

void reset()
{
    state = {};
    state.firmware = &firmware;
    state.nvidia_stage = NvidiaStage::Starting;
    now = 100;
    driver_calls = display_calls = retire_calls = unregister_calls = cpu_starts = launch_calls = 0;
    mirror_calls = refresh_calls = reports = 0;
    registration_line[0] = 0;
    mirror_ready = has_scanout = true;
    channels_retired = nvidia_paint_enabled = live_paint_enabled = joint_admission = false;
    cursor_handoff.allowed = false;
    startup = restart_result = G2D_PENDING;
    driver = display = retirement = G2D_OK;
}

void test_startup()
{
    reset();
    service_nvidia_display();
    assert(state.nvidia_stage == NvidiaStage::Starting && state.output == Output::None);
    assert(!mirror_calls && !driver_calls);
    startup = G2D_UNSUPPORTED;
    service_nvidia_display();
    assert(state.nvidia_stage == NvidiaStage::Inactive && state.output == Output::None);
    assert(!mirror_calls && !driver_calls && !retire_calls);

    reset();
    startup = G2D_OK;
    mirror_ready = false;
    service_nvidia_display();
    assert(state.nvidia_stage == NvidiaStage::Inactive && state.output == Output::None);
    assert(mirror_calls == 1 && retire_calls == 1 && !driver_calls && !display_calls && channels_retired);

    reset();
    startup = G2D_OK;
    driver = display = G2D_BUSY;
    service_nvidia_display();
    assert(state.nvidia_stage == NvidiaStage::Registering && state.output == Output::FirmwareCpu);
    assert(mirror_calls == 1 && driver_calls == 1 && !display_calls && !reports && !state.registered);
    // Each registration stage gets its own retry window.
    now += G2D_DEVICE_TIMEOUT_NS - 1;
    driver = G2D_OK;
    service_nvidia_display();
    assert(state.nvidia_stage == NvidiaStage::Registering && state.output == Output::FirmwareRender);
    assert(driver_calls == 2 && display_calls == 1 && reports == 1 && !refresh_calls);
    assert(std::strcmp(registration_line,
                       "gpu nvidia: pci=0000:01:00.0 id=10de:2d59 stage=driver-register status=0\n") == 0);
    now += G2D_DEVICE_TIMEOUT_NS - 1;
    service_nvidia_display();
    assert(state.nvidia_stage == NvidiaStage::Registering && display_calls == 2 && !nvidia_paint_enabled);
    display = G2D_OK;
    service_nvidia_display();
    assert(state.nvidia_stage == NvidiaStage::Inactive && state.output == Output::Accelerated);
    assert(driver_calls == 2 && display_calls == 3 && refresh_calls == 1 && !retire_calls);
    assert(!state.restored_frame_pending && nvidia_paint_enabled && live_paint_enabled);
}

void test_firmware_output()
{
    for (auto result : {G2D_BUSY, G2D_UNSUPPORTED, G2D_OK})
    {
        reset();
        startup = G2D_OK;
        display = result;
        has_scanout = result != G2D_OK;
        service_nvidia_display();
        const unsigned expected = has_scanout ? 1 : 0;
        assert(state.output == Output::FirmwareRender && state.registered && reports == 1);
        assert(display_calls == expected);
        if (result == G2D_BUSY)
        {
            assert(state.nvidia_stage == NvidiaStage::Registering);
            now += G2D_DEVICE_TIMEOUT_NS;
            service_nvidia_display();
            assert(display_calls == 2);
        }
        assert(state.nvidia_stage == NvidiaStage::Inactive && state.output == Output::FirmwareRender);
        assert(state.registered && !retire_calls && !refresh_calls && !nvidia_paint_enabled && !live_paint_enabled);
    }

    reset();
    startup = G2D_OK;
    driver = G2D_BUSY;
    service_nvidia_display();
    now += G2D_DEVICE_TIMEOUT_NS;
    service_nvidia_display();
    assert(state.nvidia_stage == NvidiaStage::Inactive && state.output == Output::FirmwareCpu);
    assert(driver_calls == 2 && retire_calls == 1 && !display_calls && !reports && !unregister_calls);
}

void lose_device_and_wait_for_cpu_frame()
{
    reset();
    startup = G2D_OK;
    service_nvidia_display();
    assert(state.registered && state.output == Output::Accelerated);
    state.cpu_visible = true; // Stale visibility from the previous mode.
    state.accelerated_copy_valid = true;
    cursor_handoff.allowed = true;
    retirement = G2D_BUSY;
    begin_recovery();
    assert(state.output == Output::Recovering && state.registered && !state.renderer_stopped);
    assert(!live_paint_enabled && !nvidia_paint_enabled && !cursor_handoff.allowed && !state.accelerated_copy_valid);
    schedule_nvidia_restart(now);
    assert(!launch_calls && !state.retry_after);

    retirement = G2D_OK;
    begin_recovery();
    assert(unregister_calls == 2 && retire_calls == 2 && cpu_starts == 1);
    assert(state.output == Output::FirmwareCpu && state.renderer_stopped && !state.registered && !state.cpu_visible);
    schedule_nvidia_restart(now);
    assert(!state.retry_after);

    state.cpu_visible = state.cpu_rebuild_pending = true;
    schedule_nvidia_restart(now);
    assert(!state.retry_after);
    state.cpu_rebuild_pending = false;
    schedule_nvidia_restart(now);
    assert(state.retry_after == now + first_delay);
    now += first_delay - 1;
    schedule_nvidia_restart(now);
    assert(!launch_calls);
    ++now;
    schedule_nvidia_restart(now);
    assert(launch_calls == 1 && state.nvidia_stage == NvidiaStage::Restarting && !state.renderer_stopped);
    service_nvidia_display();
    assert(state.output == Output::FirmwareCpu && !state.registered && driver_calls == 1 && display_calls == 1);
}

void test_restart()
{
    lose_device_and_wait_for_cpu_frame();
    restart_result = G2D_OK;
    display = G2D_BUSY;
    service_nvidia_display();
    assert(state.nvidia_stage == NvidiaStage::Registering && state.output == Output::FirmwareRender);
    assert(driver_calls == 2 && display_calls == 2 && reports == 2 && refresh_calls == 1);
    display = G2D_OK;
    service_nvidia_display();
    assert(state.output == Output::Accelerated && state.nvidia_stage == NvidiaStage::Inactive);
    assert(state.registered && state.restored_frame_pending && refresh_calls == 2);
    assert(state.framebuffer_generation == UINT64_MAX && state.overlay_generation == UINT64_MAX);

    lose_device_and_wait_for_cpu_frame();
    restart_result = G2D_TIMED_OUT;
    service_nvidia_display();
    assert(state.nvidia_stage == NvidiaStage::Inactive && state.output == Output::FirmwareCpu);
    assert(!state.renderer_stopped && !state.registered && state.cpu_visible);
    const auto previous_retirements = retire_calls;
    retirement = G2D_BUSY;
    now += 100 * first_delay;
    schedule_nvidia_restart(now);
    assert(retire_calls == previous_retirements + 1 && !state.renderer_stopped && state.cpu_visible);
    assert(state.output == Output::FirmwareCpu && launch_calls == 1 && refresh_calls == 1 && !state.retry_after);
    retirement = G2D_OK;
    schedule_nvidia_restart(now);
    const uint64_t second_delay = 8000000000ULL;
    assert(retire_calls == previous_retirements + 2 && state.renderer_stopped && state.cpu_visible);
    assert(state.output == Output::FirmwareCpu && state.retry_after == now + second_delay);
    now += second_delay;
    schedule_nvidia_restart(now);
    assert(state.nvidia_stage == NvidiaStage::Restarting && launch_calls == 2 && !state.registered);
    restart_result = G2D_OK;
    service_nvidia_display();
    assert(state.output == Output::Accelerated && state.restored_frame_pending && refresh_calls == 2);

    lose_device_and_wait_for_cpu_frame();
    restart_result = G2D_OK;
    display = G2D_DEVICE_LOST;
    service_nvidia_display();
    assert(state.nvidia_stage == NvidiaStage::Inactive && state.output == Output::FirmwareCpu);
    assert(unregister_calls == 3 && cpu_starts == 2 && !state.registered && !state.cpu_visible);
    assert(refresh_calls == 1 && !nvidia_paint_enabled && !live_paint_enabled);
}

void test_joint_admission()
{
    reset();
    startup = G2D_OK;
    joint_admission = true;
    display = G2D_BUSY;
    service_nvidia_display();
    assert(state.output == Output::Accelerated && state.nvidia_stage == NvidiaStage::Inactive);
    assert(state.registered && driver_calls == 1 && !display_calls && refresh_calls == 1);

    lose_device_and_wait_for_cpu_frame();
    joint_admission = true;
    restart_result = G2D_OK;
    display = G2D_BUSY;
    service_nvidia_display();
    assert(state.output == Output::Accelerated && state.nvidia_stage == NvidiaStage::Inactive);
    assert(state.registered && state.restored_frame_pending && driver_calls == 2 && display_calls == 1);
    assert(refresh_calls == 2);
}
} // namespace

int main()
{
    test_startup();
    test_firmware_output();
    test_restart();
    test_joint_admission();
    std::puts("PASS NVIDIA startup, joint registration, firmware output and retired-channel restart policy");
}
