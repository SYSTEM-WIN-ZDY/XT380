#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Production ATA/LBA48/PCI IDE driver tests against scripted hardware."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from ide_test_support import headers


ROOT = Path(__file__).resolve().parents[1]


class IdeAtaTests(unittest.TestCase):
    def test_production_ata_and_pci_paths(self):
        with tempfile.TemporaryDirectory(prefix="xj380-ide-ata-") as temporary:
            work = Path(temporary)
            headers(work)
            binary = work / "ide-ata"
            subprocess.run(
                [
                    "clang++",
                    "-std=c++17",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-g",
                    "-O1",
                    "-fsanitize=address,undefined",
                    "-fno-omit-frame-pointer",
                    "-pthread",
                    "-I",
                    str(work),
                    str(ROOT / "tests/ide_ata_harness.cpp"),
                    "-o",
                    str(binary),
                ],
                check=True,
            )
            subprocess.run(
                [str(binary)],
                check=True,
                timeout=30,
                env={
                    **os.environ,
                    "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                    "UBSAN_OPTIONS": "halt_on_error=1",
                },
            )


if __name__ == "__main__":
    unittest.main()
