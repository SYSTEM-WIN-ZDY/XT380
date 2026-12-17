"""Exact bounded equality and a host comparison against the actual USB kernel memcmp.

The benchmark is descriptive evidence, not an Intel latency or FPS assertion.
"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

class PixelCompareTests(unittest.TestCase):
    def test_equality_bounds_and_kernel_control(self):
        compilers = list(dict.fromkeys(p for name in ('g++', 'clang++') if (p := shutil.which(name))))
        if not compilers:
            self.skipTest('Host C++ compiler required')
        source = (ROOT / 'OpenXJ380/kernel/krlibc.cpp').read_text()
        start, end = source.index('int memcmp('), source.index('\nvoid *memchr(')
        control = source[start:end].replace('int memcmp(', '__attribute__((noinline)) int kernel_memcmp(', 1)
        with tempfile.TemporaryDirectory(prefix='xj380-pixel-compare-') as directory:
            work = Path(directory)
            (work / 'kernel_memcmp.inc').write_text(control)
            (work / 'functions.cpp').write_text('#include <stddef.h>\n#include <graphics/pixel_compare.h>\n#include "kernel_memcmp.inc"\nextern "C" __attribute__((noinline)) bool old_equal(const void *a, const void *b, uint64_t n)\n{ return kernel_memcmp(a, b, n) == 0; }\nextern "C" __attribute__((noinline)) bool new_equal(const void *a, const void *b, uint64_t n)\n{ return gpu::equal_pixel_bytes(a, b, n); }\n')
            for i, compiler in enumerate(compilers):
                flags = ['-std=c++17', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-fno-builtin',
                         '-I', str(work), '-idirafter', str(ROOT / 'include')]
                binary, obj = work / f'compare-{i}', work / f'functions-{i}.o'
                for sanitizers in (True, False):
                    extra = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie'] if sanitizers else []
                    subprocess.run([compiler, *flags, *extra, '-ffreestanding', '-c', str(work / 'functions.cpp'),
                                    '-o', str(obj)], check=True, timeout=60)
                    subprocess.run([compiler, *flags, *extra, '-no-pie',
                                    str(ROOT / 'tests/pixel_compare_harness.cpp'), str(obj),
                                    '-o', str(binary)], check=True, timeout=60)
                    subprocess.run([str(binary)] + ([] if sanitizers else ['--bench']), check=True, timeout=60,
                                   env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})

if __name__ == '__main__':
    unittest.main()
