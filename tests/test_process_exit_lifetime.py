# SPDX-License-Identifier: Apache-2.0
"""Actual deferred-kill and exit-message functions retain parent/list lifetimes."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ProcessExitLifetimeTests(unittest.TestCase):
    def test_parent_collection_deferred_kill_and_exit_publication(self):
        source = (ROOT / "OpenXJ380/kernel/task/pcb.cpp").read_text()

        def function(marker):
            start = source.index(marker)
            first = source.index("{", start)
            depth, end = 1, first + 1
            while depth:
                depth += (source[end] == "{") - (source[end] == "}")
                end += 1
            return source[start:end]

        markers = ["static bool process_list_contains_locked(", "static bool notify_parent_exit(",
                   "void kill_proc(", "bool kill_proc_deferred(", "static lock_node *detach_process_entry(",
                   "static bool detach_process_child("]
        with tempfile.TemporaryDirectory(prefix="xj380-process-exit-") as directory:
            work = Path(directory)
            production = "\n".join(function(marker) for marker in markers)
            source = (ROOT / "OpenXJ380/kernel/task/reaper.cpp").read_text()
            production += "\n" + function("static bool process_is_current_on_any_cpu(")
            production += "\n" + function("static pcb_t find_reapable_child(")
            exit_status = (ROOT / "OpenXJ380/include/task/exit_status.h").read_text()
            (work / "process_exit_production.inc").write_text(exit_status + "\n" + production)
            binary = work / "exit-lifetime"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-pthread",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/process_exit_lifetime_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
