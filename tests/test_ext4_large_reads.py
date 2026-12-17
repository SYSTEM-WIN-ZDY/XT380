# SPDX-License-Identifier: Apache-2.0
"""Exercise the production ext4 large-read cache with simulated frame and I/O faults."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
EXT4 = ROOT / "OpenXJ380/driver/fs/ext4"


class Ext4LargeReadTests(unittest.TestCase):
    def test_admission_invalidation_eviction_and_recovery(self):
        source = (EXT4 / "ext4.cpp").read_text()
        begin = source.index("struct LargeReadCache")
        end = source.index("\n};", begin) + len("\n};")
        with tempfile.TemporaryDirectory(prefix="xj380-ext4-large-reads-") as directory:
            work = Path(directory)
            (work / "large_reads.inc").write_text(source[begin:end] + "\n")
            binary = work / "large-reads"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-I", str(work), "-I", str(EXT4),
                            str(ROOT / "tests/ext4_large_reads_harness.cpp"), "-o", str(binary)], check=True)
            # The harness accounts for every allocated frame. LeakSanitizer
            # cannot enumerate threads on ptrace-restricted hosts.
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
