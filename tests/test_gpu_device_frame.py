"""Production device-authoritative queue and managed compositor handoff."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class GpuDeviceFrameTests(unittest.TestCase):
    def test_resident_frame_present_and_recovery(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-device-frame-") as directory:
            binary = Path(directory) / "device-frame"
            command = [compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pthread",
                       "-fno-builtin", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie",
                       "-no-pie", "-I", str(ROOT / "kernel/graphics2d"), "-idirafter", str(ROOT / "include"),
                       str(ROOT / "tests/gpu_device_frame_harness.cpp"),
                       str(ROOT / "kmod/graphics/managed_compositor.cpp"),
                       str(ROOT / "tests/graphics_perf_disabled.cpp")]
            command += [str(ROOT / "kernel/graphics2d" / name)
                        for name in ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")]
            subprocess.run(command + ["-Wl,--wrap=malloc", "-Wl,--wrap=free", "-o", str(binary)],
                           cwd=ROOT, check=True, timeout=120)
            subprocess.run([str(binary)], check=True, timeout=90,
                           env={**os.environ, "ASAN_OPTIONS": os.environ.get("ASAN_OPTIONS",
                                                                            "detect_leaks=1:halt_on_error=1"),
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
