"""Exercise production VMware presentation and pixel command encoders."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SvgaPresentTests(unittest.TestCase):
    def test_alternating_damage_batched_protocol_and_failures(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-svga-present-") as directory:
            binary = Path(directory) / "present"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
                "-ffunction-sections", "-fdata-sections", "-fsanitize=address,undefined",
                "-fno-omit-frame-pointer", "-fno-pie", "-no-pie", "-Wl,--gc-sections",
                "-I", str(ROOT / "kmod/gpu"), "-idirafter", str(ROOT / "include"),
                str(ROOT / "tests/svga_present_harness.cpp"),
                str(ROOT / "kmod/gpu/svga/vmware_backend.cpp"),
                str(ROOT / "kmod/gpu/svga/svga_dx_pixel.cpp"), "-o", str(binary),
            ], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=30, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
