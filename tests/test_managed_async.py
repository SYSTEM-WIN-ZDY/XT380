"""Exercise resumable product composition with delayed private device storage."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ManagedAsyncTests(unittest.TestCase):
    def test_delayed_completion_pool_caps_and_cpu_checkpoints(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-managed-async-") as directory:
            binary = Path(directory) / "compositor"
            command = [compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                       "-fno-builtin", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                       "-fno-pie", "-no-pie", "-idirafter", str(ROOT / "include"),
                       str(ROOT / "tests/managed_compositor_async_harness.cpp"),
                       str(ROOT / "kmod/graphics/managed_compositor.cpp"),
                       str(ROOT / "tests/graphics_perf_disabled.cpp")]
            command += [str(ROOT / "kernel/graphics2d" / name)
                        for name in ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")]
            subprocess.run(command + ["-o", str(binary)], cwd=ROOT, check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
