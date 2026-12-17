"""Execute the production PCI/MMIO boundary against independent x86 page tables."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class GpuPlatformTests(unittest.TestCase):
    def test_firmware_layouts_permissions_and_failure_boundaries(self):
        compiler = shutil.which('g++')
        if not compiler:
            self.skipTest('A host C++ compiler is required')
        source = (ROOT / 'OpenXJ380/kernel/gpu_platform.cpp').read_text()
        source = '\n'.join(line for line in source.splitlines() if not line.startswith('#include'))
        instruction = '__asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(0x277));'
        self.assertEqual(source.count(instruction), 1)
        source = source.replace(instruction, 'low = uint32_t(test_pat); high = uint32_t(test_pat >> 32);')
        with tempfile.TemporaryDirectory(prefix='xj380-gpu-platform-') as folder:
            work = Path(folder)
            (work / 'production.inc').write_text(source)
            binary = work / 'platform'
            subprocess.run([
                compiler, '-std=c++17', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
                '-I', str(work), '-idirafter', str(ROOT / 'include'),
                str(ROOT / 'tests/gpu_platform_harness.cpp'), '-o', str(binary),
            ], check=True)
            environment = {**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1', 'UBSAN_OPTIONS': 'halt_on_error=1'}
            for case in ('sparse-firmware', 'dense-firmware', 'occupied-huge', 'occupied-leaf',
                         'foreign-root', 'allocation-failure', 'no-uc-pat', 'invalid-ranges'):
                with self.subTest(case=case):
                    subprocess.run([binary, case], check=True, timeout=30, env=environment)


if __name__ == '__main__':
    unittest.main()
