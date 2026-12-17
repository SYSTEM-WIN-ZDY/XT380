"""Execute GPU startup policy against independently failing renderer/display callbacks."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_gpu_present_damage import function

ROOT = Path(__file__).resolve().parents[1]


class GpuRuntimePolicyTests(unittest.TestCase):
    def test_nvidia_registration_and_restart_preserve_display_ownership(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "kmod/graphics/gpu_runtime.cpp").read_text()
        functions = ("void begin_recovery(", "void schedule_nvidia_restart(", "void service_nvidia_display(")
        with tempfile.TemporaryDirectory(prefix="xj380-nvidia-restart-policy-") as folder:
            work = Path(folder)
            (work / "output.inc").write_text(
                ";\n".join(function(source, name) for name in ("enum class Output", "enum class NvidiaStage")) + ";\n")
            (work / "nvidia_restart.inc").write_text("\n\n".join(function(source, name) for name in functions) + "\n")
            binary = work / "restart"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-I", str(work), "-idirafter", str(ROOT / "include"),
                str(ROOT / "tests/nvidia_restart_policy_harness.cpp"), "-o", str(binary),
            ], check=True, timeout=60)
            subprocess.run([binary], check=True, timeout=30, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_explicit_gen95_selects_the_matching_adapter_on_a_hybrid_system(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "kmod/graphics/gpu_runtime.cpp").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-gen95-select-") as folder:
            work = Path(folder)
            (work / "selection.inc").write_text(function(source, "bool select_intel_gen95("))
            (work / "selection.cpp").write_text('''#include <cassert>
#include <cstring>
#include <vector>
#include "intel/intel_gen95.h"

static std::vector<GpuPciDevice> devices;
static G2DStatus enumeration_end = G2D_INVALID;
static const char *diagnostic;

G2DStatus gpu_pci_device(uint32_t index, GpuPciDevice *device)
{
    if (index >= devices.size()) return enumeration_end;
    *device = devices[index];
    return G2D_OK;
}

static void write_serial_fmt(const char *message, ...) { diagnostic = message; }
static void write_serial_string(const char *message) { diagnostic = message; }

#include "selection.inc"

int main()
{
    int discrete_cookie, integrated_cookie, second_integrated_cookie;
    GpuPciDevice discrete{}, integrated{}, peer{}, selected{};
    discrete.vendor = 0x10de;
    discrete.device = 0x1d10;
    discrete.class_code = 0x030200;
    discrete.bus = 1;
    discrete.cookie = &discrete_cookie;
    integrated.vendor = 0x8086;
    integrated.device = 0x5917;
    integrated.class_code = 0x030000;
    integrated.slot = 2;
    integrated.bars[2] = {0xd0000000, 256U * 1024 * 1024, 1};
    integrated.cookie = &integrated_cookie;
    peer = integrated;
    peer.bus = 2;
    peer.device = 0x9bc8;
    peer.cookie = &second_integrated_cookie;

    for (const auto &list : {std::vector{integrated}, std::vector{discrete, integrated},
                             std::vector{integrated, discrete}})
    {
        devices = list;
        assert(select_intel_gen95(selected));
        assert(selected.cookie == integrated.cookie && selected.device == integrated.device &&
               selected.slot == 2 && selected.bars[2].address == integrated.bars[2].address &&
               selected.bars[2].bytes == integrated.bars[2].bytes);
        assert(std::strstr(diagnostic, "gen95 selected"));
    }
    selected = {};
    devices = {discrete};
    assert(!select_intel_gen95(selected) && !selected.cookie);
    assert(std::strstr(diagnostic, "no-intel-gen95-device"));
    devices = {peer, discrete, integrated};
    assert(!select_intel_gen95(selected) && !selected.cookie);
    assert(std::strstr(diagnostic, "multiple-intel-gen95-devices"));
    devices = {integrated};
    enumeration_end = G2D_DEVICE_LOST;
    assert(!select_intel_gen95(selected) && !selected.cookie);
    assert(std::strstr(diagnostic, "intel-gen95-enumeration"));
}
''')
            binary = work / "selection"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-I", str(ROOT / "kmod/gpu"), "-idirafter", str(ROOT / "include"),
                str(work / "selection.cpp"), "-o", str(binary),
            ], check=True, timeout=60)
            subprocess.run([binary], check=True, timeout=30, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_failed_initialization_and_startup_retry_respect_display_ownership(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "kmod/graphics/gpu_runtime.cpp").read_text()
        enum = function(source, "enum class Output") + ";\n"
        policy = "\n".join(function(source, signature) for signature in (
            "void finish_failed_initialization(", "void restart_acceleration("))
        with tempfile.TemporaryDirectory(prefix="xj380-gpu-cpu-output-") as folder:
            work = Path(folder)
            (work / "policy.inc").write_text(policy)
            (work / "output.inc").write_text(enum)
            (work / "restart_mode.inc").write_text(function(source, "enum class RestartMode") + ";\n")
            (work / "policy.cpp").write_text('''#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <graphics/gpu_platform.h>
#include "output.inc"
struct Backend
{
    bool preserved;
    bool firmware_output_preserved() { return preserved; }
};
struct Pci { uint16_t vendor, device; };
static unsigned cpu_stops, gpu_restarts, releases;
static G2DStatus cpu_stop, gpu_start;
static bool display_query_timeout;
struct Renderer
{
    G2DStatus restart() { assert(cpu_stop == G2D_OK && cpu_stops && releases); ++gpu_restarts; return gpu_start; }
    bool startup_display_query_timed_out() const { return display_query_timeout; }
    G2DStatus configure_display(uint32_t, uint32_t) { return G2D_OK; }
    G2DStatus install() { return G2D_OK; }
    G2DStatus install_display() { return G2D_OK; }
};
struct CpuOutput
{
    G2DStatus stop() { ++cpu_stops; return cpu_stop; }
    void release(void *surface) { assert(cpu_stop == G2D_OK && surface); ++releases; }
};
struct DisplayState
{
#include "restart_mode.inc"
    Pci pci;
    Backend skylake, haswell;
    const void *firmware;
    Output output;
    RestartMode restart_mode{};
    Renderer virgl{}, vmware{};
    CpuOutput virtio_cpu{}, vmware_cpu{};
    struct { uint32_t horizontal_resolution, vertical_resolution; } mirror{};
    void *cpu_scanout{};
    bool cpu_visible{}, restart_wait_logged{}, renderer_stopped{}, registered{}, restored_frame_pending{};
    bool accelerated_copy_valid{};
    uint32_t restart_attempts{};
    uint64_t retry_after{}, framebuffer_generation{}, overlay_generation{};
    void *renderer{};
    struct { bool firmware_binding_ready{}; } gen95{};
} state;
static unsigned cpu_starts, target_changes;
static int firmware, mirror;
static const void *fb_target, *overlay_target;
static G2DStatus cpu_start;
static void start_cpu_output()
{
    ++cpu_starts;
    state.output = cpu_start != G2D_OK ? Output::Lost :
                   state.pci.vendor == 0x1af4 ? Output::VirtioCpu : Output::FirmwareCpu;
    state.cpu_scanout = state.output == Output::VirtioCpu ? &mirror : nullptr;
    state.cpu_visible = false;
    state.retry_after = 0;
}
static void begin_recovery() { start_cpu_output(); }
static void write_serial_string(const char *) {}
static void write_serial_fmt(const char *, ...) {}
static void serial_overlay_set_target(const void *p) { ++target_changes; overlay_target = p; }
static void fbdev_set_present_target(const void *p) { ++target_changes; fb_target = p; }
#include "policy.inc"
int main()
{
    for (uint16_t device : {0x1916, 0x5916, 0x3ea5, 0x9bc8, 0x0416})
        for (bool preserved : {false, true})
            for (G2DStatus stop : {G2D_OK, G2D_BUSY, G2D_DEVICE_LOST, G2D_TIMED_OUT})
            {
                const bool haswell = device == 0x0416;
                state = {{0x8086, device}, {!haswell && preserved},
                         {haswell && preserved}, &firmware, Output::None};
                state.renderer = haswell ? &state.haswell : &state.skylake;
                cpu_starts = target_changes = 0;
                fb_target = overlay_target = &mirror;
                finish_failed_initialization(stop, false);
                if (stop != G2D_OK)
                {
                    assert(state.output == Output::Lost && !cpu_starts && !target_changes);
                    assert(fb_target == &mirror && overlay_target == &mirror);
                }
                else if (preserved)
                {
                    assert(state.output == Output::FirmwareCpu && cpu_starts == 1 && !target_changes);
                    assert(fb_target == &mirror && overlay_target == &mirror);
                }
                else
                    assert(state.output == Output::None && !cpu_starts && target_changes == 2 &&
                           fb_target == &firmware && overlay_target == &firmware);
            }

    using Mode = DisplayState::RestartMode;
    const auto initialize = [](G2DStatus renderer_stop, G2DStatus fallback, bool timeout) {
        state = {};
        state.pci.vendor = 0x1af4;
        cpu_starts = cpu_stops = gpu_restarts = releases = 0;
        cpu_start = fallback;
        finish_failed_initialization(renderer_stop, timeout);
    };
    for (const auto stop : {G2D_OK, G2D_TIMED_OUT})
        for (const auto fallback : {G2D_OK, G2D_NO_MEMORY})
            for (const bool timeout : {false, true})
            {
                initialize(stop, fallback, timeout);
                const bool cpu_ready = stop == G2D_OK && fallback == G2D_OK;
                assert(cpu_starts == (stop == G2D_OK ? 1u : 0u));
                assert(state.output == (cpu_ready ? Output::VirtioCpu : Output::Lost));
                assert(state.restart_mode == (cpu_ready && timeout ? Mode::StartupDisplayQuery : Mode::Disabled));
            }

    initialize(G2D_OK, G2D_OK, true);
    restart_acceleration(1);
    assert(!state.retry_after && !cpu_stops && !gpu_restarts);
    state.cpu_visible = true;
    restart_acceleration(10);
    assert(state.retry_after == 2000000010ULL);
    restart_acceleration(state.retry_after - 1);
    assert(!cpu_stops && !gpu_restarts);
    cpu_stop = G2D_TIMED_OUT;
    restart_acceleration(state.retry_after);
    assert(state.output == Output::VirtioRestarting && cpu_stops == 1 && !releases && !gpu_restarts);
    assert(state.cpu_scanout && state.restart_attempts == 1);
    cpu_stop = gpu_start = G2D_OK;
    restart_acceleration(state.retry_after + 1);
    assert(cpu_stops == 2 && releases == 1 && gpu_restarts == 1 && !state.cpu_scanout);
    assert(state.output == Output::Accelerated && state.registered && state.restored_frame_pending);
    assert(state.restart_mode == Mode::Runtime && state.restart_attempts == 1);

    initialize(G2D_OK, G2D_OK, true);
    gpu_start = G2D_UNSUPPORTED;
    display_query_timeout = false;
    state.cpu_visible = true;
    restart_acceleration(100);
    restart_acceleration(state.retry_after);
    assert(state.output == Output::VirtioCpu && state.restart_mode == Mode::Disabled);
    state.cpu_visible = true;
    restart_acceleration(100000000000ULL);
    assert(cpu_stops == 1 && gpu_restarts == 1 && !state.retry_after);

    initialize(G2D_OK, G2D_OK, true);
    gpu_start = G2D_TIMED_OUT;
    display_query_timeout = true;
    uint64_t now = 1;
    for (const uint64_t delay : {2ULL, 8ULL, 30ULL})
    {
        assert(state.output == Output::VirtioCpu && !state.cpu_visible);
        state.cpu_visible = true;
        restart_acceleration(now);
        assert(state.retry_after == now + delay * 1000000000ULL);
        now = state.retry_after;
        restart_acceleration(now);
    }
    state.cpu_visible = true;
    restart_acceleration(now + 90000000000ULL);
    assert(state.output == Output::VirtioCpu && !state.retry_after && state.restart_attempts == 3);
    assert(cpu_stops == 3 && gpu_restarts == 3 && releases == 3);
}
''')
            binary = work / "policy"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-I", str(work), "-idirafter", str(ROOT / "include"), str(work / "policy.cpp"),
                "-o", str(binary),
            ], check=True, timeout=60)
            subprocess.run([binary], check=True, timeout=30, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_partial_capability_admission_and_failure_ownership(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "kmod/graphics/gpu_runtime.cpp").read_text()
        policy = function(source, "struct IntelStartup") + ";\n"
        policy += function(source, "template <class Backend>")
        with tempfile.TemporaryDirectory(prefix="xj380-gpu-admission-") as folder:
            work = Path(folder)
            (work / "policy.inc").write_text(policy)
            (work / "policy.cpp").write_text('''#include <cassert>
#include <vector>
#include <graphics/gpu_platform.h>
static void write_serial_fmt(const char *, ...) {}
static void write_serial_string(const char *) {}
#include "policy.inc"
struct Backend
{
    G2DStatus init, configure, driver, display;
    std::vector<int> calls;
    G2DStatus initialize(const GpuPciDevice &) { calls.push_back(1); return init; }
    G2DStatus configure_display(const G2DSurfaceDesc &, uint64_t) { calls.push_back(2); return configure; }
    G2DStatus install() { calls.push_back(3); return driver; }
    G2DStatus install_display() { calls.push_back(4); return display; }
};
int main()
{
    const G2DStatus statuses[]{G2D_OK, G2D_UNSUPPORTED, G2D_BUSY, G2D_DEVICE_LOST, G2D_NO_MEMORY, G2D_TIMED_OUT};
    for (const char *name : {"skylake-initialize", "haswell-initialize", "gen95-initialize"})
        for (const auto init : statuses)
            for (const auto configure : statuses)
                for (const auto driver : statuses)
                    for (const auto display : statuses)
                    {
                        Backend backend{init, configure, driver, display, {}};
                        const auto result = initialize_intel_output(backend, {}, 0, name, backend.initialize({}));
                        std::vector<int> expected{1};
                        G2DStatus status = init;
                        bool registered = false, firmware = false;
                        if (init == G2D_OK)
                        {
                            expected.push_back(2);
                            status = configure;
                            if (configure == G2D_OK || configure == G2D_UNSUPPORTED)
                            {
                                firmware = configure == G2D_UNSUPPORTED;
                                expected.push_back(3);
                                status = driver;
                                registered = driver == G2D_OK;
                                if (registered && !firmware)
                                {
                                    expected.push_back(4);
                                    status = display;
                                }
                            }
                        }
                        assert(backend.calls == expected && result.status == status);
                        assert(result.registered == registered && result.firmware_display == firmware);
                    }
}
''')
            binary = work / "policy"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-I", str(work), "-idirafter", str(ROOT / "include"), str(work / "policy.cpp"),
                "-o", str(binary),
            ], check=True, timeout=60)
            subprocess.run([binary], check=True, timeout=30, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
