"""Check cache-line coverage of the production Intel row synchronizer."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class IntelCacheTests(unittest.TestCase):
    def test_feature_admission_and_rectangle_lines(self):
        compiler = shutil.which('g++')
        if not compiler:
            self.skipTest('A host C++ compiler is required')
        with tempfile.TemporaryDirectory(prefix='xj380-intel-cache-') as directory:
            work = Path(directory)
            source = work / 'cache.cpp'
            source.write_text(r'''
#include <cassert>
#include <cstdint>
#include <set>
#include <vector>
#include "intel/intel_cache.h"

int main()
{
    const uint32_t flush = 1U << 19, flushopt = 1U << 23;
    assert(gpu::intel_has_flushopt(7, 8U << 8, flush, flushopt));
    assert(!gpu::intel_has_flushopt(6, 8U << 8, flush, flushopt));
    assert(!gpu::intel_has_flushopt(7, 16U << 8, flush, flushopt));
    assert(!gpu::intel_has_flushopt(7, 8U << 8, 0, flushopt));
    assert(!gpu::intel_has_flushopt(7, 8U << 8, flush, 0));
    for (uint32_t pitch : {64U, 128U, 7680U})
        for (uint32_t width : {1U, 4U, 28U, 64U})
            for (uint32_t offset : {0U, 1U, 4U, 63U})
            {
                // The independent byte oracle checks coverage, holes, duplicates
                // and both unaligned edges. No cache instruction touches fake memory.
                const uintptr_t start = 0x10000 + offset;
                std::set<uintptr_t> expected;
                for (uint32_t y = 0; y < 9; ++y)
                    for (uint32_t byte = 0; byte < width; ++byte)
                        expected.insert((start + y * pitch + byte) & ~uintptr_t(63));
                std::vector<uintptr_t> actual;
                const auto bytes = gpu::intel_cache_lines(reinterpret_cast<void *>(start), pitch, width, 9,
                                                         [&](uintptr_t line) { actual.push_back(line); });
                assert(std::set<uintptr_t>(actual.begin(), actual.end()) == expected);
                assert(actual.size() == expected.size() && bytes == expected.size() * 64);
            }
    auto unexpected = [](uintptr_t) { assert(false); };
    assert(gpu::intel_cache_lines(nullptr, 64, 0, 10, unexpected) == 0);
    assert(gpu::intel_cache_lines(nullptr, 64, 64, 0, unexpected) == 0);
    auto ignore = [](uintptr_t) {};
    const auto full = gpu::intel_cache_lines(reinterpret_cast<void *>(0x10000), 7680, 7680, 1080, ignore);
    const auto part = gpu::intel_cache_lines(reinterpret_cast<void *>(0x10004), 7680, 80 * 4, 40, ignore);
    assert(full == 1920ULL * 1080 * 4 && part == 6 * 64 * 40);
    assert(part < full / 500);
}
''')
            binary = work / 'cache'
            subprocess.run([compiler, '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
                            '-I', str(ROOT / 'kmod/gpu'), str(source), '-o', str(binary)],
                           check=True, timeout=60)
            subprocess.run([binary], check=True, timeout=30, env={**os.environ,
                           'ASAN_OPTIONS': os.environ.get('ASAN_OPTIONS', 'detect_leaks=1'), 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
