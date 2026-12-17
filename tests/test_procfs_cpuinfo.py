"""Exercise the production /proc/cpuinfo feature formatter with synthetic CPUID data."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "flags.inc"

static void print_flags(uint32_t edx, uint32_t ecx)
{
    char buffer[2048] = {};
    size_t pos = 0;
    append_flags(buffer, &pos, sizeof(buffer), edx, ecx);
    puts(buffer);
}

int main()
{
    assert(cpu_feature_name(31, false) == nullptr);
    assert(cpu_feature_name(32, true) == nullptr);
    assert(cpu_feature_name(32, false) == nullptr);
    print_flags(UINT32_MAX, UINT32_MAX);
    print_flags(0, 0);
}
"""


class ProcfsCpuinfoTests(unittest.TestCase):
    def test_x87_sse_context_limits_cpu_flags(self):
        source = (ROOT / "OpenXJ380/driver/fs/vfs/procfs.cpp").read_text()
        start = source.index("static const char *cpu_feature_name(")
        end = source.index("static uint32_t cpu_cache_size_kb(", start)
        with tempfile.TemporaryDirectory(prefix="xj380-cpuinfo-") as directory:
            work = Path(directory)
            (work / "flags.inc").write_text(source[start:end])
            binary = work / "cpuinfo"
            subprocess.run(["clang++", "-std=gnu++17", "-Wall", "-Wextra", "-Werror", "-Wno-c99-designator",
                            "-fsanitize=undefined", "-fno-sanitize-recover=all", "-I", str(work),
                            "-x", "c++", "-", "-o", str(binary)], input=HARNESS, text=True, check=True)
            lines = subprocess.check_output([str(binary)], text=True, timeout=5).splitlines()
        full, empty = (set(line.split()) for line in lines)
        self.assertFalse({"avx", "avx2", "fma", "f16c"} & (full | empty))
        legacy = {"fpu", "fxsr", "sse", "sse2", "pni", "ssse3", "sse4_1", "sse4_2", "aes",
                  "popcnt", "xsave", "osxsave", "rdrand", "pbe"}
        self.assertTrue(legacy <= full, legacy - full)
        self.assertFalse(legacy & empty)


if __name__ == "__main__":
    unittest.main()
