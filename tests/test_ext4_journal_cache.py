# SPDX-License-Identifier: Apache-2.0
"""Exercise the mounted ext4 writer's cache policy at the device boundary."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"


class Ext4JournalCacheTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which("clang++"), "clang++ is required")
    def test_log_bypass_home_completion_and_failure_invalidation(self):
        with tempfile.TemporaryDirectory(prefix="xj380-journal-cache-") as directory:
            binary = Path(directory) / "cache"
            # Exercise the private device callback on a synthetic pinned mapping.
            # Dead-strip unrelated filesystem operations and their dependencies.
            subprocess.run([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                "-fsanitize=address,undefined", "-fno-access-control", "-ffunction-sections",
                "-Wl,--gc-sections", CORE / "write.cpp", ROOT / "tests/ext4_journal_cache_harness.cpp",
                "-o", binary,
            ], check=True)
            subprocess.run([binary], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
