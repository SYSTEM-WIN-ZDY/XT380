"""Exercise production LAPIC calibration with asynchronous MMIO/HPET clocks."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ApicCalibrationTests(unittest.TestCase):
    def test_elapsed_brackets_device_delays_and_fallback(self):
        source = (ROOT / "OpenXJ380/kernel/intr/apic.cpp").read_text()
        start = source.index("struct LapicClockSample")
        end = source.index("void init_apic(", start)
        with tempfile.TemporaryDirectory(prefix="xj380-apic-calibration-") as temporary:
            work = Path(temporary)
            (work / "apic_calibration.inc").write_text(source[start:end])
            binary = work / "calibration"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-g", "-fno-pie", "-no-pie", "-fsanitize=address,undefined", "-I", str(work),
                            str(ROOT / "tests/apic_calibration_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
