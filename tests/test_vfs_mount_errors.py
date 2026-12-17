# SPDX-License-Identifier: Apache-2.0
"""Production VFS mount probes preserve actionable errno through cleanup."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class VfsMountErrorTests(unittest.TestCase):
    def test_actual_mount_retains_backend_error_and_success_contract(self):
        text = (ROOT / "OpenXJ380/driver/fs/vfs/vfs.cpp").read_text()
        start = text.index("errno_t vfs_mount(")
        first = text.index("{", start)
        depth, end = 1, first + 1
        while depth:
            depth += (text[end] == "{") - (text[end] == "}")
            end += 1
        with tempfile.TemporaryDirectory(prefix="xj380-mount-errno-") as directory:
            work = Path(directory)
            (work / "mount.inc").write_text(text[start:end])
            binary = work / "mount"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/vfs_mount_errors_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10,
                           env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                                    UBSAN_OPTIONS="halt_on_error=1"))


if __name__ == "__main__":
    unittest.main()
