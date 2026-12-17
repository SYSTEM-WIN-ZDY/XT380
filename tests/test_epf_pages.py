"""Exercise user mappings, private ELF snapshots, and ordered frame retirement."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_elf_loader import ROOT, function


class EpfPageTests(unittest.TestCase):
    def test_new_user_pages_preserve_nx_ownership_and_rollback_table_oom(self):
        source = (ROOT / "OpenXJ380/kernel/memory/page.cpp").read_text()
        helpers = source[source.index("void page_table_clear("):source.index("page_table_t *page_table_create(")]
        ranges = source[source.index("void unmap_page("):source.index("bool page_map_new_user_page(")]
        header = (ROOT / "OpenXJ380/include/mm/page.h").read_text()
        image_flag = next(line for line in header.splitlines() if line.startswith("#define PTE_PRIVATE_IMAGE "))
        with tempfile.TemporaryDirectory(prefix="xj380-epf-pages-") as directory:
            work = Path(directory)
            (work / "image_flag.inc").write_text(image_flag + "\n")
            (work / "production.inc").write_text(helpers + ranges + function(source, "bool page_map_new_user_page("))
            binary = work / "pages"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-no-pie",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/epf_page_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           # LeakSanitizer cannot inspect threads under the
                           # sandbox's ptrace. The harness accounts every frame.
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
