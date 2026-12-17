"""Check the product's packed scanout publication against the generic CPU API."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class PixelPublishTests(unittest.TestCase):
    def test_exact_pixels_padding_admission_and_unaligned_tails(self):
        compilers = list(dict.fromkeys(path for name in ("g++", "clang++") if (path := shutil.which(name))))
        if not compilers:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-pixel-publish-") as directory:
            for index, compiler in enumerate(compilers):
                with self.subTest(compiler=compiler):
                    binary = Path(directory) / ("publish-" + str(index))
                    subprocess.run([
                        compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                        "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                        "-idirafter", str(ROOT / "include"), str(ROOT / "tests/pixel_publish_harness.cpp"),
                        str(ROOT / "kernel/graphics2d/surface.cpp"), str(ROOT / "kernel/graphics2d/cpu.cpp"),
                        "-o", str(binary),
                    ], check=True, timeout=60)
                    subprocess.run([binary], check=True, timeout=30, env={
                        **os.environ, "ASAN_OPTIONS": os.environ.get("ASAN_OPTIONS", "detect_leaks=1"), "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
