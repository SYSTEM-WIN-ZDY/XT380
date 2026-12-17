# SPDX-License-Identifier: Apache-2.0
"""Check the production software checksum and its freestanding link contract."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class Ext4Crc32cTests(unittest.TestCase):
    def test_vectors_seeds_unaligned_and_chained_updates(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-ext4-crc32c-") as directory:
            binary = Path(directory) / "checksum"
            subprocess.run(["clang++", "-std=c++17", "-O0", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            str(ROOT / "tests/ext4_crc32c_harness.cpp"), "-o", str(binary)],
                           check=True, capture_output=True)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            result = subprocess.run([str(binary)], env=environment, capture_output=True, check=True, timeout=30)
            self.assertIn(b"chained updates passed", result.stdout)

    def test_no_runtime_initialization_or_hardware_requirement(self):
        for tool in ("clang++", "nm", "readelf"):
            if not shutil.which(tool):
                self.skipTest(tool + " is required")
        with tempfile.TemporaryDirectory(prefix="xj380-ext4-crc32c-link-") as directory:
            source = Path(directory) / "checksum.cpp"
            output = Path(directory) / "checksum.o"
            source.write_text('#include "crc32c.h"\n'
                              'uint32_t probe(uint32_t seed, const uint8_t *p, __SIZE_TYPE__ n)\n'
                              '{ return xjext4::detail::crc32c_update(seed, p, n); }\n')
            subprocess.run(["clang++", "-std=c++17", "-O0", "-ffreestanding", "-fno-exceptions", "-fno-rtti",
                            "-fno-threadsafe-statics", "-mno-sse", "-mno-sse2", "-mno-red-zone", "-nostdinc",
                            "-I" + str(ROOT / "OpenXJ380/include"),
                            "-I" + str(ROOT / "OpenXJ380/driver/fs/ext4"),
                            "-c", str(source), "-o", str(output)], check=True, capture_output=True)
            undefined = subprocess.run(["nm", "-u", str(output)], check=True, capture_output=True).stdout
            self.assertEqual(undefined.strip(), b"", undefined)
            sections = subprocess.run(["readelf", "-SW", str(output)], check=True, capture_output=True).stdout
            self.assertNotIn(b".init_array", sections)
            self.assertNotIn(b".ctors", sections)
            self.assertIn(b".rodata.", sections)


if __name__ == "__main__":
    unittest.main()
