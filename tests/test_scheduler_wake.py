"""Kill a production wakeup at both preparation boundaries; terminal stays terminal."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SchedulerWakeTests(unittest.TestCase):
    def test_terminal_races_and_publication_order(self):
        source = (ROOT / "OpenXJ380/kernel/task/scheduler.cpp").read_text()
        start = source.index("int scheduler_wake_task_cpu(tcb_t task)")
        end = source.index("EXPORT_SYMBOL(scheduler_wake_task);", start)
        production = source[start:end]
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstddef>
enum TaskStatus { CREATE, RUNNING, WAIT, DEATH, START, FUTEX, OUT, ZOMBIE };
constexpr int TASK_IDLE_LEVEL = 1;
struct Task { TaskStatus status; int task_level; uint64_t eevdf_vruntime, wakeup_time, credit; size_t cpu_id = 0; };
using tcb_t = Task *;
struct spin_t { bool held = false; };
struct lock_queue { spin_t lock; };
struct PROCESSOR_INFO { lock_queue *scheduler_queue; };
static lock_queue queue;
static PROCESSOR_INFO cpu{&queue};
constexpr size_t MAX_CPU_NUM = 1;
static struct { uint64_t vruntime_floor; } scheduler_references[MAX_CPU_NUM];
static size_t get_cpu_num() { return 1; }
static PROCESSOR_INFO *get_cpu(size_t index) { return index == 0 ? &cpu : nullptr; }
static void terminate();
static unsigned phase, gets, credits;
static void spin_lock(spin_t *lock) { assert(!lock->held); lock->held = true; if (phase == 1) terminate(); }
static void spin_unlock(spin_t *lock) { assert(lock->held); lock->held = false; }
static Task caller{RUNNING, 0, 9000, 0, 0}, target;
static tcb_t current = &caller;
static TaskStatus killed_status;
static void terminate()
{
    __atomic_store_n(&target.status, killed_status, __ATOMIC_RELEASE);
}
static uint64_t wakeup_base_vruntime_locked(PROCESSOR_INFO *target_cpu, uint64_t floor)
{
    assert(target_cpu == &cpu && queue.lock.held && floor == 0);
    ++gets;
    return current && current->task_level != TASK_IDLE_LEVEL ? current->eevdf_vruntime : 0;
}
static void apply_eevdf_wakeup_credit(tcb_t task, uint64_t base)
{
    ++credits;
    assert(queue.lock.held);
    assert(task == &target && task->wakeup_time == 0);
    // No observer may see START with half-prepared timing state.
    assert(__atomic_load_n(&task->status, __ATOMIC_ACQUIRE) != START);
    task->credit = base + 73;
    if (phase == 2) terminate();
}
''' + production + r'''
static void reset()
{
    target = {WAIT, 0, 123, 9876, 0};
    current = &caller;
    phase = gets = credits = 0;
}
int main()
{
    reset();
    scheduler_wake_task(nullptr);
    assert(gets == 0 && credits == 0);
    const TaskStatus unchanged[] = {CREATE, RUNNING, DEATH, START, FUTEX, OUT, ZOMBIE};
    for (TaskStatus state : unchanged)
    {
        reset(); target.status = state;
        scheduler_wake_task(&target);
        assert(target.status == state && target.wakeup_time == 9876 && target.credit == 0);
        assert(gets == 0 && credits == 0);
    }
    reset();
    assert(scheduler_wake_task_cpu(&target) == 0);
    assert(target.status == START && target.wakeup_time == 0 && target.credit == 9073);
    assert(gets == 1 && credits == 1);
    reset(); current = nullptr;
    scheduler_wake_task(&target);
    assert(target.status == START && target.credit == 73);
    reset(); Task idle{RUNNING, TASK_IDLE_LEVEL, 9999, 0, 0}; current = &idle;
    scheduler_wake_task(&target);
    assert(target.status == START && target.credit == 73);
    const TaskStatus terminal[] = {DEATH, OUT};
    for (TaskStatus state : terminal)
        for (unsigned hook = 1; hook <= 2; ++hook)
        {
            reset(); killed_status = state; phase = hook;
            assert(scheduler_wake_task_cpu(&target) == -1);
            assert(__atomic_load_n(&target.status, __ATOMIC_ACQUIRE) == state);
            assert(gets == (hook == 1 ? 0U : 1U) && credits == (hook == 1 ? 0U : 1U));
            assert(!queue.lock.held);
        }
    puts("Scheduler wake prepares before publication and cannot revive DEATH/OUT PASS");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-scheduler-wake-") as temporary:
            work = Path(temporary)
            (work / "wake.cpp").write_text(harness)
            executable = work / "wake"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fno-pie", "-no-pie", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            str(work / "wake.cpp"), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=10,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
