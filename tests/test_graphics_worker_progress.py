"""Exercise the real GPU worker's progress budget and notification boundary."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    first = source.index(signature)
    end = source.index("{", first) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[first:end]


class GraphicsWorkerProgressTests(unittest.TestCase):
    def test_productive_drain_budget_idle_and_wake_before_wait(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "kernel/graphics2d/platform.cpp").read_text()
        code = r"""#include <cassert>
#include <cstdint>
#include <cstdio>
#include <graphics/accel2d.h>
struct Stop {};
using tcb_t = void *;
static tcb_t worker_task;
static uint32_t worker_event;
static uint64_t now, step_time;
static unsigned productive, calls, waits, yields, wakes;
static bool forever, notify_during_step;
static tcb_t get_current_task() { return reinterpret_cast<void *>(16); }
static uint64_t nanoTime() { return now; }
static void g2d_platform_notify_worker();
static G2DStatus g2d_service_step(bool *progress)
{
    ++calls;
    now += step_time;
    *progress = forever || calls <= productive;
    if (notify_during_step) g2d_platform_notify_worker();
    return *progress ? G2D_PENDING : G2D_OK;
}
static void scheduler_yield() { ++yields; throw Stop{}; }
static void scheduler_wait_event(const uint32_t *event, uint64_t ns)
{
    assert(event == &worker_event && ns == 1000000ULL);
    ++waits;
    if (notify_during_step) assert(*event == 1);
    else assert(*event == 0);
    throw Stop{};
}
static void scheduler_wake_task(tcb_t task) { assert(task == get_current_task()); ++wakes; }
"""
        code += function(source, "void worker(void *)")
        code += "\n" + function(source, "void g2d_platform_notify_worker()").replace(
            "void g2d_platform_notify_worker()", "static void g2d_platform_notify_worker()", 1)
        code += r"""
static void run(unsigned jobs, uint64_t ns, bool continuous = false, bool notify = false)
{
    now = 0; step_time = ns; productive = jobs;
    calls = waits = yields = wakes = 0;
    forever = continuous; notify_during_step = notify;
    worker_event = 1;
    try { worker(nullptr); } catch (Stop &) {}
    assert(worker_task == get_current_task());
}
int main()
{
    run(2, 1);
    assert(calls == 3 && waits == 1 && !yields);
    run(0, 1);
    assert(calls == 1 && waits == 1 && !yields);
    run(0, 1, true);
    assert(calls == 64 && yields == 1 && !waits);
    run(0, 600000, true);
    assert(calls == 2 && yields == 1 && !waits);
    run(0, 1, false, true);
    assert(calls == 1 && waits == 1 && wakes == 1 && worker_event == 1);
    std::puts("GPU worker: productive draining, 64-step/1-ms limits, idle wait and wake publication PASS");
}
"""
        with tempfile.TemporaryDirectory(prefix="xj380-gpu-progress-") as directory:
            work = Path(directory)
            (work / "worker.cpp").write_text(code)
            binary = work / "worker"
            subprocess.run([compiler, "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                            "-idirafter", str(ROOT / "include"), str(work / "worker.cpp"), "-o", str(binary)],
                           check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
