# SPDX-License-Identifier: Apache-2.0
"""Actual worker/queue/scheduler publication with controlled CPU/allocator adapters."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    position = source.index("{", start)
    depth, end = 1, position + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class KernelWorkerTests(unittest.TestCase):
    def test_prepared_publication_failure_and_immediate_exit(self):
        with tempfile.TemporaryDirectory(prefix="xj380-kernel-worker-") as temporary:
            work = Path(temporary)
            platform = (ROOT / "tests/kernel_worker_harness.cpp").read_text()
            prefix, body = platform.split("// HOST_IMPLEMENTATION\n", 1)
            (work / "platform.h").write_text(prefix)
            (work / "harness.cpp").write_text('#include "platform.h"\n' + body)
            for name in ("task/kernel_worker.h", "task/pcb.h", "task/scheduler.h", "user/user.h", "cpu/fpu.h",
                         "lock_queue.h", "krlibc.h", "mm/frame.h", "proto.hpp", "dlinker.h",
                         "fs/vfs/vfs.h", "syscall/syscall.h"):
                path = work / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text('#include "platform.h"\n')
            queue = (ROOT / "OpenXJ380/kernel/lock_queue.cpp").read_text()
            (work / "queue.inc").write_text("\n".join(function(queue, marker) for marker in (
                "static inline void queue_append_node(", "size_t queue_enqueue_preallocated(",
                "bool queue_detach_preallocated(")))
            scheduler = (ROOT / "OpenXJ380/kernel/task/scheduler.cpp").read_text()
            (work / "scheduler.inc").write_text("\n".join(function(scheduler, marker) for marker in (
                "static size_t add_task_impl(", "size_t add_task_preallocated(",
                "size_t add_task_preallocated_prefer_ap(")))
            desktop = (ROOT / "graphics/desktop.cpp").read_text()
            (work / "dock_startup.inc").write_text(function(desktop, "void task_dock_service_init()"))
            binary = work / "worker"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-pthread",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "OpenXJ380/kernel/task/kernel_worker.cpp"), str(work / "harness.cpp"),
                            "-o", str(binary)], check=True)
            result = subprocess.run([str(binary)], capture_output=True, text=True, check=True, timeout=30,
                                    env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                         "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
            self.assertIn("prepared kernel worker scenarios passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
