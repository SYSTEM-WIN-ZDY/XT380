"""Exercise the production cursor owner and MMIO protocol, without an Intel GPU."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

class IntelCursorTests(unittest.TestCase):
    def test_display_plane_and_retirement(self):
        with tempfile.TemporaryDirectory(prefix='xj380-intel-cursor-') as folder:
            binary = Path(folder) / 'cursor'
            subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-fno-builtin',
                            '-idirafter', str(ROOT / 'include'), str(ROOT / 'tests/intel_skylake_cursor_harness.cpp'),
                            str(ROOT / 'kmod/gpu/intel/intel_skylake_cursor.cpp'),
                            str(ROOT / 'kmod/gpu/intel/intel_memory.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': os.environ.get('ASAN_OPTIONS', 'detect_leaks=1'),
                                'UBSAN_OPTIONS': 'halt_on_error=1'})

if __name__ == '__main__':
    unittest.main()
