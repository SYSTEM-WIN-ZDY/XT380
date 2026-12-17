"""Replay sub-tick blocking and idle transitions against the extracted production scheduler.

One control restores unaccounted voluntary blocks and wakeups that rewind
consumed vruntime. A separate control discards only the idle queue's progress
before waking two old sleepers or admitting two new tasks. Both exercise the
production timer and selector with an ordinary four-ms-slice producer.
"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SchedulerFairnessTests(unittest.TestCase):
    def test_subtick_accounting_wakeup_domains_and_bounded_dispatch(self):
        source = (ROOT / "OpenXJ380/kernel/task/scheduler.cpp").read_text()
        references = source[source.index("struct SchedulerReferences"):
                            source.index("/*\n * Keep boot/fatal")]
        scheduler = source[source.index("static inline bool is_task_schedulable"):
                           source.index("void scheduler_yield()")]
        wake = source[source.index("static uint64_t wakeup_base_vruntime_locked("):
                      source.index("EXPORT_SYMBOL(scheduler_wake_task);")]
        production = references + scheduler + wake
        legacy = production.replace("    charge_current_eevdf_runtime(current, elapsed);",
                                    "    (void)elapsed; // Control: old WAIT-before-tick bursts were never billed.")
        self.assertNotEqual(legacy, production)
        self.assertEqual(legacy.count("task->eevdf_vruntime < placed_vruntime"), 1)
        legacy = legacy.replace("task->eevdf_vruntime < placed_vruntime",
                                "task->eevdf_vruntime > placed_vruntime")
        with tempfile.TemporaryDirectory(prefix="xj380-scheduler-fairness-") as temporary:
            directory = Path(temporary)
            for label, content in (("fixed", production), ("legacy", legacy)):
                with self.subTest(policy=label):
                    (directory / "scheduler_fairness_production.inc").write_text(content)
                    executable = directory / label
                    command = [os.environ.get("CXX", "c++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra",
                               "-Werror", "-Wno-unused-function", "-fno-pie", "-no-pie",
                               "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(directory),
                               str(ROOT / "tests/scheduler_fairness_harness.cpp"), "-o", str(executable)]
                    if label == "legacy":
                        command.insert(1, "-DLEGACY_POLICY=1")
                    subprocess.run(command, check=True, timeout=45)
                    subprocess.run([str(executable)], check=True, timeout=20,
                                   env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                        "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
