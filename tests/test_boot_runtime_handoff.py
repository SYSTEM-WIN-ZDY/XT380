"""Dispatch a worker at both boot handoff boundaries, including a pending IRQ."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


HARNESS = r"""
#include <cassert>
#include <cstdint>
static bool no_interrupt, irq_enabled, scheduler_enabled, dispatching;
static unsigned worker_count, workers_with_irqs;
static uint64_t scheduler_depth;
static void disable_intr() { irq_enabled = false; }
static void enable_intr();
#define close_interrupt disable_intr()
#define open_interrupt enable_intr()
static void scheduler_restore_depth(uint64_t depth) { scheduler_depth = depth; }
#include "restore.inc"

static void dispatch_worker()
{
    // New kernel workers start with IF set. Process/thread creation restores
    // this entry state subject to the shared boot IRQ policy.
    bool caller_irq = irq_enabled;
    dispatching = true;
    irq_enabled = true;
    restore_runtime_state(0, true);
    ++worker_count;
    workers_with_irqs += irq_enabled;
    irq_enabled = caller_irq;
    dispatching = false;
}
static void scheduler_start()
{
    scheduler_enabled = true;
    dispatch_worker(); // An AP may dispatch as soon as the global gate opens.
}
static void enable_intr()
{
    irq_enabled = true;
    if (scheduler_enabled && !dispatching) dispatch_worker(); // A pending BSP timer after STI.
}
static void handoff()
{
#include "handoff.inc"
}
static void reset()
{
    no_interrupt = true;
    irq_enabled = scheduler_enabled = dispatching = false;
    scheduler_depth = worker_count = workers_with_irqs = 0;
}
int main()
{
    // Control: the previous order dispatches workers with the boot policy
    // still set, leaving IF cleared even though their entry IF was set.
    reset();
    scheduler_start();
    open_interrupt;
    no_interrupt = false;
    assert(worker_count == 2 && workers_with_irqs == 0);

    reset();
    handoff();
    assert(!no_interrupt && scheduler_enabled && irq_enabled && !scheduler_depth);
    assert(worker_count == 2 && workers_with_irqs == worker_count);
}
"""


class BootRuntimeHandoffTests(unittest.TestCase):
    def test_workers_observe_runtime_policy_before_dispatch(self):
        pcb = (ROOT / "OpenXJ380/kernel/task/pcb.cpp").read_text()
        restore = function(pcb, "static void restore_runtime_state(")
        for path in ("special/main.cpp", "OpenXJ380/kernel/main.cpp"):
            with self.subTest(path=path), tempfile.TemporaryDirectory(prefix="xj380-boot-handoff-") as directory:
                work = Path(directory)
                source = (ROOT / path).read_text()
                boundary = source.rindex("    scheduler_start();")
                start = source.rfind("\n\n", 0, boundary)
                end = source.index("\n\n", boundary)
                (work / "handoff.inc").write_text(source[start:end])
                (work / "restore.inc").write_text(restore)
                (work / "handoff.cpp").write_text(HARNESS)
                binary = work / "handoff"
                subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2",
                                str(work / "handoff.cpp"), "-o", str(binary)], check=True)
                subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
