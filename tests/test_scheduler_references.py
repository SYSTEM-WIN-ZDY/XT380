# SPDX-License-Identifier: Apache-2.0
"""Exercise the production selection/publication/interrupt lifetime handshake."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SchedulerReferenceTests(unittest.TestCase):
    def test_selected_task_and_previous_kernel_stack_remain_pinned(self):
        source = (ROOT / "OpenXJ380/kernel/task/scheduler.cpp").read_text()
        references = source[source.index("struct SchedulerReferences"):source.index("/*\n * Keep boot/fatal")]
        scheduler = source[source.index("static inline bool is_task_schedulable"):
                           source.index("void scheduler_yield()")]
        # Exercise the exact queue mutations on which scheduler membership depends.
        queue = (ROOT / "OpenXJ380/kernel/lock_queue.cpp").read_text()
        mutations = (queue[queue.index("static inline void queue_append_node("):queue.index("lock_queue *queue_init(")]
                     + queue[queue.index("size_t queue_enqueue_ref("):queue.index("bool queue_detach_preallocated(")]
                     + queue[queue.index("void *queue_remove_data("):queue.index("void *queue_remove_node(")])
        with tempfile.TemporaryDirectory(prefix="xj380-scheduler-references-") as directory:
            work = Path(directory)
            (work / "queue_mutations.inc").write_text(mutations)
            (work / "scheduler_production.inc").write_text(references + "\n" + scheduler)
            binary = work / "scheduler"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-I", str(work),
                            str(ROOT / "tests/scheduler_references_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
