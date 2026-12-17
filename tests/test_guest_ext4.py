# SPDX-License-Identifier: Apache-2.0
"""Read markers created after the observer opens a real GPT/ext4 image."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from guest_ext4 import GuestExt4


class GuestExt4Tests(unittest.TestCase):
    def test_progress_lookup_uses_bounded_reads_and_observes_new_files(self):
        for tool in ("mke2fs", "debugfs", "sgdisk"):
            if not shutil.which(tool):
                self.skipTest(tool + " is required")
        with tempfile.TemporaryDirectory(prefix="xj380-guest-ext4-") as temporary:
            work = Path(temporary)
            stage, root, image = work / "stage", work / "root.ext4", work / "guest.img"
            (stage / "users/runtimeprobe").mkdir(parents=True)
            for path, size in ((root, 32 * 1024 * 1024), (image, 48 * 1024 * 1024)):
                with path.open("wb") as output:
                    output.truncate(size)
            subprocess.run(["mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-d", str(stage), str(root)],
                           check=True, capture_output=True)
            subprocess.run(["sgdisk", "--clear", "--new=1:2048:+32M", "--typecode=1:8300", str(image)],
                           check=True, capture_output=True)

            def copy_root():
                with root.open("rb") as source, image.open("r+b") as output:
                    output.seek(2048 * 512)
                    shutil.copyfileobj(source, output)

            copy_root()
            marker = b"JDK_DONE observer-token\n"
            with GuestExt4(image) as guest:
                self.assertTrue(guest.exists("/users/runtimeprobe"))
                self.assertFalse(guest.exists("/users/runtimeprobe/done.txt"))
                with self.assertRaises(ValueError):
                    guest.exists("/users/../users")
                self.assertFalse(guest.contains("/users/runtimeprobe/done.txt", marker))
                with self.assertRaises(KeyError):
                    guest.read_file("/users/runtimeprobe/done.txt")
                for invalid in ("/users/runtimeprobe", "users/runtimeprobe", "/users/../users"):
                    with self.subTest(path=invalid), self.assertRaises(ValueError):
                        guest.read_file(invalid)
                token = work / "token"
                token.write_bytes(marker)
                subprocess.run(["debugfs", "-w", "-R", "write " + str(token) + " /users/runtimeprobe/done.txt",
                                str(root)], check=True, capture_output=True)
                copy_root()
                before = guest.read_bytes
                self.assertTrue(guest.exists("/users/runtimeprobe/done.txt"))
                self.assertTrue(guest.contains("/users/runtimeprobe/done.txt", marker))
                self.assertLess(guest.read_bytes - before, 256 * 1024)
                self.assertEqual(guest.read_file("/users/runtimeprobe/done.txt", len(marker)), marker)
                with self.assertRaisesRegex(ValueError, "not a small"):
                    guest.read_file("/users/runtimeprobe/done.txt", len(marker) - 1)
                self.assertFalse(guest.contains("/users/runtimeprobe/done.txt", b"wrong-token"))
                with self.assertRaises(ValueError):
                    guest.contains("/users/runtimeprobe/done.txt", b"")


if __name__ == "__main__":
    unittest.main()
