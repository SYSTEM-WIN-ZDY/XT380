# SPDX-License-Identifier: Apache-2.0
"""Exercise ext4 read batching and partial user copies through the real syscalls."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class Ext4UserReadTests(unittest.TestCase):
    def test_read_pread_readv_and_non_ext4_requests(self):
        source = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
        constants = [line for line in source.splitlines() if line.startswith("static constexpr size_t USER_IO")]
        signatures = ("static uint8_t *allocate_user_io_bounce(", "static int64_t read_to_user_buffer(",
                      "static int64_t pipe_read_to_user_buffer(",
                      "static uint64_t read_from_handle(", "sys_(read,", "sys_(pread,", "sys_(readv,")
        with tempfile.TemporaryDirectory(prefix="xj380-ext4-user-read-") as temporary:
            work = Path(temporary)
            (work / "user_read.inc").write_text("\n".join(constants + [function(source, s) for s in signatures]))
            binary = work / "user_read"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra",
                            "-Werror", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/ext4_user_read_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10,
                           env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
