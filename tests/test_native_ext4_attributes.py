# SPDX-License-Identifier: Apache-2.0
"""Persisted POSIX metadata and fast/mapped links, including every durable I/O cut."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"


def run(*args, **options):
    result = subprocess.run(list(map(str, args)), capture_output=True, **options)
    if result.returncode:
        raise AssertionError(f"{args}: {result.stdout!r}\n{result.stderr.decode(errors='replace')}")
    return result


class NativeExt4AttributesTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for program in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(program):
                raise unittest.SkipTest(program + " is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-ext4-attributes-")
        cls.work = Path(cls.temporary.name)
        cls.binary = cls.work / "attributes"
        sources = [CORE / (name + ".cpp") for name in
                   ("native", "journal", "write", "directory_index", "directory_hash", "mapping", "orphan", "namespace", "attributes", "xattr")]
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", *sources,
            ROOT / "tests/native_ext4_attributes_harness.cpp", "-o", cls.binary)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:quarantine_size_mb=32",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.files = cls.work / "files"
        cls.files.mkdir()
        (cls.files / "source").write_bytes(b"original source bytes")
        (cls.files / "source").chmod(0o644)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def fixture(self, block, legacy=False):
        image = self.work / f"fixture-{block}-{legacy}.img"
        if not image.exists():
            with image.open("wb") as stream:
                stream.truncate(32 * 1024 * 1024)
            features = "^orphan_file,^extent,^64bit" if legacy else "^orphan_file"
            run("mke2fs", "-q", "-F", "-t", "ext4", "-b", block, "-I", "256", "-O", features,
                "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", self.files, image)
        return image

    def test_metadata_and_links_linux_interoperability(self):
        for block in (1024, 2048, 4096):
            for scenario in range(5):
                with self.subTest(block=block, scenario=scenario):
                    output = self.work / "normal.img"
                    run(self.binary, self.fixture(block), output, scenario, "normal", env=self.environment)
                    if scenario == 0:
                        info = run("debugfs", "-R", "stat /source", output).stdout
                        self.assertIn(b"Mode:  0600", info)
                        self.assertIn(b"User: 70000", info)
                        self.assertIn(b"Group: 80000", info)
                        self.assertIn(b"ffffffff:ee6b27fc", info)  # -1 second + 999999999ns
                        self.assertIn(b"80000000:1d6f3455", info)  # epoch 1 + 123456789ns

    def test_every_metadata_and_link_write_flush_cut(self):
        for block in (1024, 2048, 4096):
            for scenario in range(5):
                with self.subTest(block=block, scenario=scenario):
                    result = run(self.binary, self.fixture(block), self.work / "recovered.img", scenario, "crash",
                                 env=self.environment)
                    print(f"block={block} scenario={scenario}: " + result.stdout.decode().strip(), flush=True)

    def test_classic_map_symlink_transition_and_crash_recovery(self):
        for block in (1024, 2048, 4096):
            for scenario in (2, 3, 4):
                with self.subTest(block=block, scenario=scenario):
                    run(self.binary, self.fixture(block, legacy=True), self.work / "legacy.img", scenario,
                        "crash" if scenario == 3 else "normal", env=self.environment)


if __name__ == "__main__":
    unittest.main()
