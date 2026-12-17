# SPDX-License-Identifier: Apache-2.0
"""Exercise the actual mount syscall's references and error propagation."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SysMountLifetimeTests(unittest.TestCase):
    def test_success_failure_and_unsupported_flags_release_references(self):
        source = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
        start = source.index("sys_(mount,")
        end = source.index("{", start) + 1
        depth = 1
        while depth:
            depth += (source[end] == "{") - (source[end] == "}")
            end += 1
        with tempfile.TemporaryDirectory(prefix="xj380-sys-mount-") as directory:
            work = Path(directory)
            (work / "sys_mount.inc").write_text(source[start:end])
            binary = work / "mount"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                            "-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-I", str(work), str(ROOT / "tests/sys_mount_lifetime_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1", "UBSAN_OPTIONS": "halt_on_error=1"})
