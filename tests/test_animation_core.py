"""Execute the production integer curves and timeline without kernel services."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


class AnimationCoreTests(unittest.TestCase):
    def test_curves_interpolation_and_timeline(self):
        compiler = shutil.which("c++")
        if compiler is None:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-animation-core-") as directory:
            binary = Path(directory) / "animation-core"
            subprocess.run(
                [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=undefined", "-fno-sanitize-recover=all",
                 "-I", str(ROOT / "include"),
                 str(ROOT / "tests/animation_core_harness.cpp"),
                 str(ROOT / "graphics/animation/core.cpp"), "-o", str(binary)],
                check=True,
            )
            subprocess.run([str(binary)], check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
