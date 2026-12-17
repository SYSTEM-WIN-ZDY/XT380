"""Run the production event counter with sanitizers and competing host threads."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class EventFdTests(unittest.TestCase):
    def test_counter_overflow_semaphore_faults_and_concurrency(self):
        with tempfile.TemporaryDirectory(prefix="xj380-eventfd-") as temporary:
            work = Path(temporary)
            source = (ROOT / "OpenXJ380/kernel/task/eventfd.cpp").read_text()
            (work / "eventfd.inc").write_text(re.sub(r"^#include.*\n", "", source, flags=re.M))
            header = (ROOT / "OpenXJ380/include/fs/vfs/vfs.h").read_text()
            types = header[header.index("typedef errno_t (*vfs_mount_t)"):header.index("enum {")]
            types += header[header.index("typedef struct vfs_callback {"):header.index("typedef struct vfs_filesystem {")]
            (work / "vfs_types.inc").write_text(types)
            binary = work / "eventfd"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=gnu++17", "-pthread", "-O1", "-g",
                            "-Wall", "-Wextra", "-Werror", "-Wno-c99-designator", "-Wno-unused-function",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/eventfd_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
