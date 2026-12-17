"""Exercise production mmap placement with low V8 hints and exact Linux reservations."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class MmapHintTests(unittest.TestCase):
    def test_hints_fixed_noreplace_races_and_file_failure(self):
        with tempfile.TemporaryDirectory(prefix="xj380-mmap-hint-") as temporary:
            work = Path(temporary)
            source = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
            (work / "mmap.inc").write_text("\n".join(function(source, marker) for marker in (
                "static bool mapped_page_intersects(",
                "static bool user_range_available(", "static uint64_t find_user_mmap_range(",
                "static uint64_t prot_to_pte_flags(", "sys_(mmap,")))
            binary = work / "mmap"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra",
                            "-Werror", "-pthread", "-fsanitize=address,undefined", "-I", str(work),
                            str(ROOT / "tests/mmap_hint_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
