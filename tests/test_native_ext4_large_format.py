# SPDX-License-Identifier: Apache-2.0
"""Large native formatter plans and a Linux-checked 32 GiB plus one-block tail."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"


class NativeLargeFormatTests(unittest.TestCase):
    def test_large_arena_and_linux_checked_sparse_format(self):
        for tool in ("clang++", "e2fsck", "debugfs", "nm"):
            if not shutil.which(tool):
                self.skipTest(tool + " is required")
        with tempfile.TemporaryDirectory(prefix="xj380-large-native-format-") as temporary:
            work = Path(temporary)
            binary = work / "formatter"
            flags = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
            result = subprocess.run([*flags, str(CORE / "format.cpp"), str(CORE / "native.cpp"),
                                     str(ROOT / "tests/native_ext4_large_format_harness.cpp"), "-o", str(binary)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            result = subprocess.run([str(binary), "plan"], capture_output=True, text=True,
                                    timeout=45, env=environment)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("zero-I/O checks passed", result.stdout)
            image = work / "native-32GiB-one-block-tail.img"
            size = (32 << 30) + 4096
            result = subprocess.run([str(binary), str(image), str(size)], capture_output=True, text=True,
                                    timeout=120, env=environment)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("257 groups", result.stdout)
            self.assertEqual(image.stat().st_size, size)
            self.assertLess(image.stat().st_blocks * 512, 16 << 20)
            for backup in (None, 243 * 32768):
                command = ["e2fsck", "-fn"]
                if backup is not None:
                    command += ["-b", str(backup), "-B", "4096"]
                result = subprocess.run([*command, str(image)], capture_output=True, text=True, timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("Pass 5:", result.stdout)
            with image.open("rb") as stream:
                stream.seek(1024)
                superblock = stream.read(1024)
                self.assertEqual(struct.unpack_from("<I", superblock, 4)[0], size // 4096)
                self.assertEqual(superblock[0x174], 7)
                stream.seek(4096 + 256 * 64)
                final = stream.read(64)
                self.assertEqual(struct.unpack_from("<H", final, 12)[0], 1)
                # A one-block final group cannot hold its own inode table.
                self.assertLess(struct.unpack_from("<I", final, 8)[0], 256 * 32768)
            result = subprocess.run(["debugfs", "-R", "ls -p /", str(image)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("lost+found", result.stdout)
            output = work / "format.o"
            result = subprocess.run(["clang++", "-std=gnu++17", "-O2", "-ffreestanding", "-fno-builtin",
                                     "-nostdinc", "-nostdlib", "-fno-exceptions", "-fno-rtti",
                                     "-fno-stack-protector", "-mno-red-zone", "-I", str(ROOT / "OpenXJ380/include"),
                                     "-c", str(CORE / "format.cpp"), "-o", str(output)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(subprocess.run(["nm", "-u", str(output)], check=True,
                                            capture_output=True, text=True).stdout, "")


if __name__ == "__main__":
    unittest.main()
