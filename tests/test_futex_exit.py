# SPDX-License-Identifier: Apache-2.0
"""Exercise production futex group-exit races and masked kernel notifications."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class FutexExitTests(unittest.TestCase):
    def test_terminal_waiter_cleanup_and_yield(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-futex-exit-") as directory:
            work = Path(directory)
            for name in ("task/pcb.h", "task/scheduler.h", "task/termination.h", "cpu/lock.h",
                         "mm/page.h", "mm/uaccess.h", "mm/hhdm.h", "mm/lazyalloc.h", "proto.hpp"):
                path = work / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("#pragma once\n")
            shutil.copyfile(ROOT / "OpenXJ380/include/task/futex.h", work / "task/futex.h")
            harness = (ROOT / "tests/futex_exit_harness.cpp").read_text().replace(
                "FUTEX_PRODUCTION_SOURCE", str(ROOT / "OpenXJ380/kernel/task/futex.cpp"))
            signal = (ROOT / "OpenXJ380/kernel/syscall/signal.cpp").read_text()
            begin = signal.index("bool signals_pending_quick(")
            body = signal.index("{", begin)
            depth, end = 1, body + 1
            while depth:
                depth += (signal[end] == "{") - (signal[end] == "}")
                end += 1
            (work / "signal_production.inc").write_text(signal[begin:end].replace("sigset_t ", "uint64_t "))
            (work / "harness.cpp").write_text(harness)
            binary = work / "harness"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(work / "harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
