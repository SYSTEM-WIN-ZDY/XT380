"""Check bounded SVGA completion polling and the existing fault/timeout path."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SvgaPollTests(unittest.TestCase):
    def test_short_completion_budget_and_slow_host_timeout(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "kmod/gpu/svga/svga_command.cpp").read_text()
        start = source.index("G2DStatus VmwareSvga::execute_context(")
        end = source.index("\nG2DStatus VmwareSvga::stop_command_queue()", start)
        code = r"""#include <cassert>
#include <cstdint>
#include <cstdio>
#include <graphics/accel2d_driver.h>
static uint64_t now, complete_at, first_sleep;
static unsigned sleeps, polls;
static uint64_t gpu_now_ns() { return now; }
static void gpu_sleep_ns(uint64_t ns)
{
    assert(ns == 100000 && now >= 100000);
    if (!sleeps) first_sleep = now;
    ++sleeps;
    now += 4000000; // A short guest sleep can defer until a timer tick.
}
class VmwareSvga
{
public:
    uint32_t next_fence_{};
    bool native_fault_{}, native_async_{}, healthy_{true};
    G2DStatus submit_context(const uint32_t *, uint32_t, uint32_t, G2DDriverFence) { return G2D_PENDING; }
    G2DStatus poll(G2DDriverFence)
    {
        ++polls;
        now += 10000;
        return now >= complete_at ? G2D_OK : G2D_PENDING;
    }
    G2DStatus execute_context(const uint32_t *, uint32_t, uint32_t);
};
""" + source[start:end] + r"""
int main()
{
    uint32_t command = 0;
    for (uint64_t completion : {10000ULL, 50000ULL, 2000000ULL, 2000000000ULL})
    {
        now = first_sleep = sleeps = polls = 0;
        complete_at = completion;
        VmwareSvga device;
        const auto status = device.execute_context(&command, 1, 0);
        if (completion < 100000)
            assert(status == G2D_OK && !sleeps && now < 100000);
        else
            assert(sleeps && first_sleep >= 100000 && first_sleep <= 130000);
        if (completion > G2D_DEVICE_TIMEOUT_NS)
            assert(status == G2D_TIMED_OUT && device.native_fault_ && !device.healthy_);
        else
            assert(status == G2D_OK && !device.native_fault_ && device.healthy_);
        assert(polls < 1000);
    }
    std::puts("SVGA completion polling: bounded short wait, scheduler fallback and DMA fault timeout PASS");
}
"""
        code = code.replace("#include <cstdio>", "#include <cstdio>\n#include <initializer_list>")
        with tempfile.TemporaryDirectory(prefix="xj380-svga-poll-") as directory:
            work = Path(directory)
            (work / "poll.cpp").write_text(code)
            binary = work / "poll"
            subprocess.run([compiler, "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                            "-idirafter", str(ROOT / "include"), str(work / "poll.cpp"), "-o", str(binary)],
                           check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
