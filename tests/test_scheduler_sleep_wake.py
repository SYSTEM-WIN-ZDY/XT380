"""Prevent sleep/wake publication hazards with deterministic handoffs.

The production functions are extracted unchanged except for test-only pause
hooks between their existing operations. No guest, timing lottery, or scheduler
ABI change is involved. A delayed old wake must not erase a new WAIT deadline,
and terminal tasks must remain terminal at every publication boundary.
"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def once(source, before, after):
    if source.count(before) != 1:
        raise AssertionError("Production pause boundary changed: " + before)
    return source.replace(before, after)


class SchedulerSleepWakeTests(unittest.TestCase):
    def test_publication_preserves_deadlines_and_terminal_states(self):
        source = (ROOT / "OpenXJ380/kernel/task/scheduler.cpp").read_text()
        references = source[source.index("struct SchedulerReferences"):
                            source.index("// Only this CPU's IRQ-masked")]
        runnable = source[source.index("static inline bool is_current_task_runnable("):
                          source.index("static inline uint64_t task_sched_slice(")]
        start = source.index("static inline uint64_t task_sched_slice(")
        end = source.index("static inline uint64_t vruntime_delta(", start)
        helpers = source[start:end]
        helpers = once(helpers, "        task->wakeup_time = 0;",
                       "        task->wakeup_time = 0;\n        test_hook(ExpiredDeadlineCleared, task);")
        start = source.index("void scheduler_sleep_ns(")
        end = source.index("EXPORT_SYMBOL(scheduler_sleep_ns);", start)
        sleep = source[start:end]
        sleep = once(sleep, "        current->wakeup_time = wakeup_time;",
                     "        current->wakeup_time = wakeup_time;\n        test_hook(SleepDeadlineStored, current);")
        sleep = once(sleep, "    spin_unlock(&queue->lock);",
                     "    test_hook(SleepWaitPublished, current);\n    spin_unlock(&queue->lock);")
        sleep = once(sleep, "    expected = START;",
                     "    test_hook(SleepResumeReady, current);\n    expected = START;")
        start = source.index("void scheduler_wait_event(")
        end = source.index("static uint64_t wakeup_base_vruntime_locked(", start)
        event = source[start:end]
        event = once(event, "        current->wakeup_time = deadline;",
                     "        test_hook(EventConditionChecked, current);\n        current->wakeup_time = deadline;")
        start = source.index("int scheduler_wake_task_cpu(")
        end = source.index("EXPORT_SYMBOL(scheduler_wake_task);", start)
        wake = source[start:end]
        wake = once(wake, "    spin_lock(&queue->lock);",
                    "    test_hook(WakeObservedWait, task);\n    spin_lock(&queue->lock);")
        base = source[source.index("static uint64_t wakeup_base_vruntime_locked("):
                      source.index("int scheduler_wake_task_cpu(")]
        with tempfile.TemporaryDirectory(prefix="xj380-scheduler-sleep-wake-") as temporary:
            work = Path(temporary)
            (work / "scheduler_production.inc").write_text(references + runnable + helpers + sleep + event + base + wake)
            executable = work / "sleep-wake"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-pthread", "-g", "-Wall", "-Wextra",
                            "-Werror", "-fno-pie", "-no-pie", "-fsanitize=address,undefined",
                            "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/scheduler_sleep_wake_harness.cpp"), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=10, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
