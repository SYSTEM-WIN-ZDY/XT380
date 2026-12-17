# SPDX-License-Identifier: Apache-2.0
"""Exercise the production RTC-to-HPET clock with independent clock phases."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class RealtimeClockTests(unittest.TestCase):
    def test_phase_utc_boot_and_concurrent_initialization(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        source = (ROOT / "OpenXJ380/driver/rtc.cpp").read_text()
        begin = source.index("uint64_t realtime_ns()")
        body = source.index("{", begin)
        depth, end = 1, body + 1
        while depth:
            depth += (source[end] == "{") - (source[end] == "}")
            end += 1
        with tempfile.TemporaryDirectory(prefix="xj380-realtime-") as directory:
            work = Path(directory)
            (work / "realtime_production.inc").write_text(source[begin:end])
            binary = work / "harness"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                            "-pthread", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-I", str(work), str(ROOT / "tests/realtime_clock_harness.cpp"), "-o", str(binary)],
                           check=True)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1")
            for scenario in ("phase", "utc", "no-clock", "race"):
                with self.subTest(scenario=scenario):
                    subprocess.run([str(binary), scenario], check=True, env=environment, timeout=15)


if __name__ == "__main__":
    unittest.main()
