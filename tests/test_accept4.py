"""Check accepted socket flags before publication and cleanup on user-copy failure."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class Accept4Tests(unittest.TestCase):
    def test_flags_pins_output_bounds_cleanup_and_scheduler_queries(self):
        with tempfile.TemporaryDirectory(prefix="xj380-accept4-") as temporary:
            work = Path(temporary)
            sockets = (ROOT / "OpenXJ380/driver/fs/vfs/socketfs.cpp").read_text()
            syscalls = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
            (work / "accept4.inc").write_text(function(sockets, "static int socketfs_publish(") + "\n" +
                function(sockets, "int socket_accept4(") + "\n" + "\n".join(
                function(syscalls, marker) for marker in ("sys_(accept4,", "static bool scheduler_query_is_current(",
                                                          "sys_(sched_getparam,", "sys_(sched_getscheduler,")))
            binary = work / "accept4"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra",
                            "-Werror", "-fsanitize=address,undefined", "-I", str(work),
                            str(ROOT / "tests/accept4_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
