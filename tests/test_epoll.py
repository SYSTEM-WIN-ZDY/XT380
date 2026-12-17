"""Exercise production epoll with checked lock, descriptor and user-copy adapters."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function
from linux_abi_test_support import without_includes

ROOT = Path(__file__).resolve().parents[1]


class EpollTests(unittest.TestCase):
    def test_callbacks_snapshots_signals_and_descriptor_pins(self):
        with tempfile.TemporaryDirectory(prefix="xj380-epoll-") as temporary:
            work = Path(temporary)
            headers = ROOT / "OpenXJ380/include"
            (work / "poll_types.inc").write_text(without_includes(headers / "task/poll.h"))
            (work / "fd_api.inc").write_text(without_includes(headers / "syscall/fd_lifetime.h"))
            types = (headers / "fs/vfs/vfs.h").read_text()
            start = types.index("enum {\n    file_none")
            (work / "fd_types.inc").write_text(types[start:types.index("};", start) + 2])
            source = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
            (work / "epoll.inc").write_text("\n".join(function(source, marker) for marker in (
                "static epoll_file_t *epoll_from_handle(", "static int epoll_snapshot(",
                "static void epoll_release_snapshot(", "static void epoll_advance_cursor(",
                "static int epoll_poll_tree(",
                "static int epoll_poll_node(vfs_node_t node, uint32_t events, uint32_t *revents, bool *notifying =",
                "static int epoll_graph_check(",
                "sys_(epoll_ctl,", "sys_(epoll_wait,")))
            binary = work / "epoll"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g", "-pthread",
                            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-I", str(work),
                            str(ROOT / "tests/epoll_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
