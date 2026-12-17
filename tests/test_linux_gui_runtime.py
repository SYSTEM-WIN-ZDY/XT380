# SPDX-License-Identifier: Apache-2.0
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class LinuxGuiRuntimeTests(unittest.TestCase):
    def test_private_runtime_and_real_peer(self):
        with tempfile.TemporaryDirectory(prefix='xj380-linux-gui-build-') as directory:
            binary = Path(directory) / 'runtime'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-O1', '-g',
                            '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            str(ROOT / 'tests/linux_gui_runtime_harness.cpp'), '-o', str(binary)], check=True)
            result = subprocess.run([str(binary)], check=False, timeout=15)
            if result.returncode == 77:
                raise unittest.SkipTest('host policy denied the local raw socket syscall')
            if result.returncode:
                raise subprocess.CalledProcessError(result.returncode, [str(binary)])


if __name__ == '__main__':
    unittest.main()
