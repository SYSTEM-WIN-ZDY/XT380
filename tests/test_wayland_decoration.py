# SPDX-License-Identifier: Apache-2.0
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class WaylandDecorationTests(unittest.TestCase):
    def test_negotiation_and_toplevel_lifetime(self):
        with tempfile.TemporaryDirectory(prefix='xj380-wayland-decoration-') as directory:
            binary = Path(directory) / 'decoration'
            subprocess.run([
                os.environ.get('CXX', 'clang++'), '-std=c++11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', str(ROOT / 'tests/wayland_decoration_harness.cpp'),
                str(ROOT / 'OpenXJ380/user/wayland/server.cpp'), '-o', str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=15)


if __name__ == '__main__':
    unittest.main()
