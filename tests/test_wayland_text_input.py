# SPDX-License-Identifier: Apache-2.0
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class WaylandTextInputTests(unittest.TestCase):
    def test_text_input_v3_wire_and_focus(self):
        with tempfile.TemporaryDirectory(prefix="xj380-wayland-text-") as directory:
            binary = Path(directory) / "text-input"
            subprocess.run([
                os.environ.get("CXX", "clang++"), "-std=c++11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", str(ROOT / "tests/wayland_text_input_harness.cpp"),
                str(ROOT / "OpenXJ380/user/wayland/server.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
