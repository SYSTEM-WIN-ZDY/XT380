# SPDX-License-Identifier: Apache-2.0
"""Check live pipe waiter identity and lock release before a reschedule request."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


HERE = Path(__file__).resolve().parent
PIPE_SOURCE = HERE.parent / "OpenXJ380/driver/fs/vfs/pipefs.cpp"


class PipeWakeTests(unittest.TestCase):
    def test_live_waiter_reschedules_after_unlock(self):
        source = PIPE_SOURCE.read_text()
        start = source.index("struct PipeWaiter\n{")
        end = source.index("static bool pipe_wait_on(", start)
        with tempfile.TemporaryDirectory(prefix="xj380-pipe-wake-") as directory:
            work = Path(directory)
            (work / "pipe_wake.inc").write_text(source[start:end])
            binary = work / "pipe-wake"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g",
                            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-omit-frame-pointer", "-I", str(work), str(HERE / "pipe_wake_harness.cpp"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, cwd=work, timeout=10,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
