# SPDX-License-Identifier: Apache-2.0
"""Bound report-write validation work while Maven-style deleted lock files stay open."""
import os
from pathlib import Path
import shutil
import tempfile
import unittest
from test_ext4_write_bounds import CORE, ROOT, run


class Ext4OrphanScalingTests(unittest.TestCase):
    def test_report_write_with_many_held_unlinked_files(self):
        for tool in ("clang++", "mke2fs", "e2fsck"):
            if not shutil.which(tool):
                self.skipTest(tool + " is required")
        with tempfile.TemporaryDirectory(prefix="xj380-orphan-scaling-") as temporary:
            work = Path(temporary)
            harness = work / "orphan-scaling"
            sources = [CORE / (name + ".cpp") for name in
                       ("native", "journal", "write", "mapping", "orphan", "namespace", "attributes", "xattr",
                        "directory_index", "directory_hash")]
            run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", *sources,
                ROOT / "tests/ext4_orphan_scaling_harness.cpp", "-o", harness)
            files = work / "root"
            files.mkdir()
            (files / "report").write_bytes(b" " * 26)
            for index in range(64):
                (files / f"lock-{index:03}").touch()
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:quarantine_size_mb=16",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            for block in (1024, 4096):
                with self.subTest(block=block):
                    image = work / f"{block}.img"
                    with image.open("wb") as stream:
                        stream.truncate(32 * 1024 * 1024)
                    run("mke2fs", "-q", "-F", "-t", "ext4", "-b", block, "-I", "256", "-O", "^orphan_file",
                        "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", files, image)
                    result = run(harness, image, work / "checked.img", env=environment, timeout=180)
                    print(f"block={block}: " + result.stdout.decode().strip(), flush=True)


if __name__ == "__main__":
    unittest.main()
