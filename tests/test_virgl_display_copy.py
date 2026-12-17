"""Validate VirGL scanout damage, retirement and readback with independent GPU pixels."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class VirglDisplayCopyTests(unittest.TestCase):
    def test_gpu_scanouts_and_copy_failures(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-virgl-display-copy-") as directory:
            binary = Path(directory) / "display-copy"
            subprocess.run([
                compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fno-builtin", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"),
                str(ROOT / "tests/virgl_display_copy_harness.cpp"),
                str(ROOT / "kmod/gpu/virtio/virgl_backend.cpp"),
                str(ROOT / "kmod/gpu/virtio/virgl_pixel.cpp"), "-o", str(binary),
            ], check=True, timeout=90)
            subprocess.run([str(binary)], check=True, timeout=30, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=1:halt_on_error=1",
                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
