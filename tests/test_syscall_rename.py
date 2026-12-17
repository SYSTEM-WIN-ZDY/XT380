# SPDX-License-Identifier: Apache-2.0
"""Exercise actual rename syscalls with observable namespace and FD references."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SyscallRenameTests(unittest.TestCase):
    def test_native_replace_is_single_operation_and_cross_device_does_not_delete(self):
        source = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
        first = source.index("// Native ext4 owns replacement as one journal transaction.")
        last = source.index("sys_(symlink,", first)
        with tempfile.TemporaryDirectory(prefix="xj380-syscall-rename-") as directory:
            work = Path(directory)
            (work / "syscall_rename_production.inc").write_text(source[first:last])
            binary = work / "rename"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/syscall_rename_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
