# SPDX-License-Identifier: Apache-2.0
"""Check ext4's preferred I/O size independently of disk geometry and accounting."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]
EXT4 = ROOT / "OpenXJ380/driver/fs/ext4"


class Ext4StatTests(unittest.TestCase):
    def test_stat_statx_and_statfs(self):
        source = (EXT4 / "ext4.cpp").read_text()
        statx = function((ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text(), "sys_(statx,")
        with tempfile.TemporaryDirectory(prefix="xj380-ext4-stat-") as directory:
            work = Path(directory)
            (work / "stat.inc").write_text("\n\n".join(function(source, "int " + name + "(")
                                                       for name in ("ext4fs_stat", "ext4fs_statfs")))
            # Exercise the kernel conversion without emulating user memory or pathname lookup.
            start = statx.index("struct statx kstatx;")
            (work / "statx.inc").write_text(statx[start:statx.index("if (!copy_to_user_pagedir(", start)])
            binary = work / "stat"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra",
                            "-Werror", "-fno-access-control", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-I", work, "-I", EXT4, ROOT / "tests/ext4_stat_harness.cpp", "-o", binary], check=True)
            subprocess.run([binary], check=True, timeout=10,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
