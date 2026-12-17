# SPDX-License-Identifier: Apache-2.0
"""Original namespace transactions tested against independent Linux fixtures."""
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


class NativeExt4NamespaceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for program in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(program):
                raise unittest.SkipTest(program + " is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-native-namespace-")
        cls.work = Path(cls.temporary.name)
        cls.harness = cls.work / "namespace"
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", CORE / "native.cpp",
            CORE / "journal.cpp", CORE / "write.cpp", CORE / "directory_index.cpp", CORE / "directory_hash.cpp", CORE / "mapping.cpp", CORE / "orphan.cpp", CORE / "xattr.cpp", CORE / "attributes.cpp", CORE / "namespace.cpp",
            ROOT / "tests/native_ext4_namespace_harness.cpp", "-o", cls.harness)
        cls.environment = dict(os.environ,
                               ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:quarantine_size_mb=32",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.files = cls.work / "files"
        (cls.files / "dir-a/sub").mkdir(parents=True)
        (cls.files / "dir-b").mkdir()
        (cls.files / "source").write_bytes(b"source payload" * 130)
        (cls.files / "target").write_bytes(b"target payload" * 110)
        (cls.files / "dir-a/file").write_bytes(b"cross source payload" * 75)
        (cls.files / "dir-b/file").write_bytes(b"cross target payload" * 95)
        (cls.files / "dir-a/sub/child").write_bytes(b"directory move contents")
        (cls.files / "hard-source").write_bytes(b"hard link data")
        (cls.files / "hard-alias").hardlink_to(cls.files / "hard-source")
        (cls.files / "sym").symlink_to("source")
        os.link(cls.files / "sym", cls.files / "sym-alias", follow_symlinks=False)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def fixture(self, block):
        image = self.work / f"fixture-{block}.img"
        if not image.exists():
            with image.open("wb") as output:
                output.truncate(32 * 1024 * 1024)
            run("mke2fs", "-q", "-F", "-t", "ext4", "-b", block, "-I", "256", "-O", "^orphan_file",
                "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", self.files, image)
            # mke2fs -d preserves regular hard links but copies symlinks into
            # separate inodes. Build this legal edge with independent tools.
            for command in ("rm /sym-alias", "ln /sym /sym-alias", "set_inode_field /sym links_count 2"):
                run("debugfs", "-w", "-R", command, image)
            run("e2fsck", "-fn", image)
        return image

    def test_namespace_operations_checksums_links_and_directory_growth(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                run(self.harness, self.fixture(block), self.work / f"normal-{block}.img", "normal",
                    env=self.environment)

    def test_every_namespace_write_and_flush_cut_is_atomic_and_fsck_clean(self):
        for block in (1024, 2048, 4096):
            for scenario in range(6):
                with self.subTest(block=block, scenario=scenario):
                    result = run(self.harness, self.fixture(block), self.work / f"recovered-{block}.img", scenario,
                                 env=self.environment)
                    print(f"block={block}: " + result.stdout.decode().strip(), flush=True)

    def test_indexed_directory_mutations_preserve_linux_compatibility(self):
        files = self.work / "indexed-files"
        files.mkdir()
        for index in range(500):
            (files / f"indexed-entry-{index:04d}").write_bytes(b"")
        for suffix, features in (("typed", "^orphan_file"), ("legacy", "^orphan_file,^filetype")):
            with self.subTest(format=suffix):
                image = self.work / f"indexed-{suffix}.img"
                with image.open("wb") as output:
                    output.truncate(32 * 1024 * 1024)
                run("mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-I", "256", "-O", features,
                    "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", files, image)
                run("e2fsck", "-fyD", image)
                run(self.harness, image, self.work / f"indexed-{suffix}-after.img", "indexed", env=self.environment)

    def test_torn_root_inode_checkpoint_recovers_before_strict_mount(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                run(self.harness, self.fixture(block), self.work / f"root-tear-{block}.img", "torn-root",
                    env=self.environment)

    def test_inode_allocation_initializes_unused_groups(self):
        image = self.work / "lazy-inodes.img"
        files = self.work / "lazy-empty-root"
        files.mkdir()
        with image.open("wb") as output:
            output.truncate(16 * 1024 * 1024)
        run("mke2fs", "-q", "-F", "-t", "ext4", "-b", "1024", "-I", "256", "-N", "128",
            "-O", "^orphan_file", "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", files, image)
        run(self.harness, image, self.work / "lazy-inodes-after.img", "lazy-inodes", env=self.environment)
        run(self.harness, image, self.work / "lazy-inode-crash-after.img", "lazy-inode-crash", env=self.environment)

    def test_in_place_rename_on_full_directory_and_disk_and_all_crash_cuts(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                files = self.work / f"full-directory-{block}"
                (files / "lost+found").mkdir(parents=True)
                (files / "lost+found/filler").write_bytes(b"")
                (files / "source").write_bytes(b"")
                # Dot, dotdot, lost+found, source consume 60 record bytes.
                # Fill every remaining byte with minimal, aligned records.
                remaining = block - 12 - 60
                index = 0
                while remaining >= 40:
                    (files / f"{index:012d}").write_bytes(b"")
                    remaining -= 20
                    index += 1
                (files / ("z" * (remaining - 8))).write_bytes(b"")
                image = self.work / f"full-directory-{block}.img"
                with image.open("wb") as output:
                    output.truncate(16 * 1024 * 1024)
                run("mke2fs", "-q", "-F", "-t", "ext4", "-b", block, "-I", "256", "-O", "^orphan_file",
                    "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", files, image)
                with image.open("rb") as stream:
                    stream.seek(1024 + 0xc)
                    available = int.from_bytes(stream.read(4), "little")
                run("debugfs", "-w", "-R", f"fallocate /lost+found/filler 0 {available - 1}", image)
                run("e2fsck", "-fn", image)
                run(self.harness, image, self.work / f"full-directory-after-{block}.img", "full-directory-rename",
                    env=self.environment)
                result = run(self.harness, self.fixture(block), self.work / f"in-place-crash-{block}.img", 6,
                             env=self.environment)
                print(f"block={block}: " + result.stdout.decode().strip(), flush=True)


if __name__ == "__main__":
    unittest.main()
