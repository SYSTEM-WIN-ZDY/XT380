# SPDX-License-Identifier: Apache-2.0
"""Exercise SMBIOS capacity parsing and the production control-center formatter."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class SmbiosMemoryTests(unittest.TestCase):
    def test_capacity_parser_and_control_center_format(self):
        compiler = shutil.which("clang++") or shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        formatter = function((ROOT / "user/ctrlmenu/cm_graph.cpp").read_text(),
                             "void ctrlmenu_format_memory(")
        with tempfile.TemporaryDirectory(prefix="xj380-smbios-memory-") as directory:
            work = Path(directory)
            (work / "smbios_format_memory.inc").write_text(formatter)
            binary = work / "smbios-memory"
            subprocess.run([
                compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-I", str(work), "-idirafter", str(ROOT / "include"),
                str(ROOT / "tests/smbios_memory_harness.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
