# SPDX-License-Identifier: Apache-2.0
"""Actual GPT editor, independently checked by Linux GPT tools; no real disks."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class PartitionTableTests(unittest.TestCase):
    def test_preservation_stale_selection_and_every_io_failure(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ required")
        with tempfile.TemporaryDirectory(prefix="xj380-partition-editor-") as temporary:
            work = Path(temporary)
            binary, image = work / "editor", work / "disk.img"
            flags = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                     "-idirafter", str(ROOT / "OpenXJ380/include")]
            subprocess.run([*flags, str(ROOT / "OpenXJ380/kernel/installer/partition_table.cpp"),
                            str(ROOT / "tests/partition_table_harness.cpp"), "-o", str(binary)], check=True)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1")
            result = subprocess.run([str(binary), str(image)], env=environment, check=True,
                                    capture_output=True, text=True)
            self.assertIn("foreign entries and data preserved", result.stdout)
            self.assertIn("saturated PMBR accepted; strict GPT diagnostics", result.stdout)
            if shutil.which("sgdisk"):
                result = subprocess.run(["sgdisk", "-v", str(image)], check=True,
                                        capture_output=True, text=True)
                self.assertIn("No problems found", result.stdout)


if __name__ == "__main__":
    unittest.main()
