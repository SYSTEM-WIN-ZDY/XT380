# SPDX-License-Identifier: Apache-2.0
"""Adversarial ext4 writer inventories and recovery-policy checks."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"


def run(*arguments, **options):
    result = subprocess.run(list(map(str, arguments)), capture_output=True, **options)
    if result.returncode:
        raise AssertionError(f"{arguments}: {result.stdout!r}\n{result.stderr.decode(errors='replace')}")
    return result


class Ext4WriteBoundsTests(unittest.TestCase):
    def test_protected_blocks_and_recovery_are_validated_before_writes(self):
        for tool in ("clang++", "mke2fs"):
            if not shutil.which(tool):
                self.skipTest(tool + " is required")
        with tempfile.TemporaryDirectory(prefix="xj380-ext4-bounds-") as temporary:
            work = Path(temporary)
            harness = work / "bounds"
            run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", CORE / "native.cpp",
                CORE / "journal.cpp", CORE / "write.cpp", CORE / "directory_index.cpp", CORE / "directory_hash.cpp", CORE / "mapping.cpp", CORE / "orphan.cpp", CORE / "xattr.cpp", CORE / "attributes.cpp", CORE / "namespace.cpp", ROOT / "tests/ext4_write_bounds_harness.cpp",
                "-o", harness)
            files = work / "root"
            files.mkdir()
            (files / "target").write_bytes(bytes((i * 79 + 7) % 256 for i in range(12000)))
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            for block in (1024, 2048, 4096):
                with self.subTest(block=block):
                    image = work / (str(block) + ".img")
                    with image.open("wb") as stream:
                        stream.truncate(48 * 1024 * 1024)
                    run("mke2fs", "-q", "-F", "-t", "ext4", "-b", block, "-I", "256", "-O",
                        "^orphan_file", "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", files, image)
                    result = run(harness, image, env=environment, timeout=30)
                    self.assertIn(b"forbidden replay rejected", result.stdout)


if __name__ == "__main__":
    unittest.main()
