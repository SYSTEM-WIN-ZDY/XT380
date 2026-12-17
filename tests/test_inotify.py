"""Execute the production inotify queue/lifetime code through checked host adapters."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class InotifyTests(unittest.TestCase):
    def test_events_faults_overflow_retirement_and_competing_readers(self):
        with tempfile.TemporaryDirectory(prefix="xj380-inotify-") as temporary:
            work = Path(temporary)
            source = (ROOT / "OpenXJ380/kernel/task/inotify.cpp").read_text()
            header = (ROOT / "OpenXJ380/include/task/inotify.h").read_text()
            (work / "inotify.inc").write_text(re.sub(r"^#(?:include|pragma).*\n", "", header + source, flags=re.M))
            vfs = (ROOT / "OpenXJ380/include/fs/vfs/vfs.h").read_text()
            types = vfs[vfs.index("typedef errno_t (*vfs_mount_t)"):vfs.index("enum {")]
            types += vfs[vfs.index("typedef struct vfs_callback {"):vfs.index("typedef struct vfs_filesystem {")]
            (work / "vfs_types.inc").write_text(types)
            binary = work / "inotify"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=gnu++17", "-pthread", "-O1", "-g",
                            "-Wall", "-Wextra", "-Werror", "-Wno-c99-designator", "-Wno-unused-function",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/inotify_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30)


if __name__ == "__main__":
    unittest.main()
