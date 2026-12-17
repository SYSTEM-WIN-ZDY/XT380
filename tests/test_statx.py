"""Run the production statx handler used by libuv's asynchronous fstat path."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class StatxTests(unittest.TestCase):
    def test_descriptor_paths_flags_and_result_mask(self):
        with tempfile.TemporaryDirectory(prefix="xj380-statx-") as temporary:
            work = Path(temporary)
            source = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
            (work / "statx.inc").write_text(function(source, "sys_(statx,"))
            binary = work / "statx"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra",
                            "-Werror", "-fsanitize=address,undefined", "-I", str(work),
                            str(ROOT / "tests/statx_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
