# SPDX-License-Identifier: Apache-2.0
"""Exercise production xattr syscall user-copy, VFS dispatch and node retention."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SyscallXattrTests(unittest.TestCase):
    def test_all_forms_errors_permissions_and_fd_lifetime(self):
        header = (ROOT / "OpenXJ380/include/fs/vfs/vfs.h").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-syscall-xattr-") as directory:
            work = Path(directory)
            (work / "vfs_xattr_api.inc").write_text(header[header.index("struct vfs_xattr_ops"):
                                                         header.index("struct fd {")])
            for source, target in (("driver/fs/vfs/xattr.cpp", "vfs_xattr_production.inc"),
                                   ("kernel/syscall/xattr.cpp", "syscall_xattr_production.inc")):
                code = (ROOT / "OpenXJ380" / source).read_text()
                # Only platform headers are replaced. All function bodies are unchanged.
                (work / target).write_text("\n".join(line for line in code.splitlines()
                                                     if not line.startswith("#include")))
            binary = work / "xattr"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/syscall_xattr_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
