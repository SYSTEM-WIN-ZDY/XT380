import os
from pathlib import Path
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[1]


class DesktopEntryTests(unittest.TestCase):
    def test_metadata_and_argument_templates(self):
        with tempfile.TemporaryDirectory(prefix="xj380-desktop-entry-") as work:
            binary = Path(work) / "test"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", str(ROOT / "tests/desktop_entry_harness.cpp"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__": unittest.main()
