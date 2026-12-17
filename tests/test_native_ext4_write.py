# SPDX-License-Identifier: Apache-2.0
"""Exercise original bounded writes and JBD2 recovery on real ext4 fixtures."""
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


class NativeExt4WriteTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(tool):
                raise unittest.SkipTest(tool + " is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-native-write-")
        cls.work = Path(cls.temporary.name)
        cls.harness = cls.work / "writer"
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", CORE / "native.cpp",
            CORE / "journal.cpp", CORE / "write.cpp", CORE / "directory_index.cpp", CORE / "directory_hash.cpp", CORE / "mapping.cpp", CORE / "orphan.cpp", CORE / "xattr.cpp", CORE / "attributes.cpp", CORE / "namespace.cpp", ROOT / "tests/native_ext4_write_harness.cpp",
            "-o", cls.harness)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.files = cls.work / "root"
        cls.files.mkdir()
        cls.payload = bytes((i * 79 + 7) % 256 for i in range(12000))
        (cls.files / "target").write_bytes(cls.payload)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def fixture(self, name, block=4096, *, files=None, options=()):
        image = self.work / (name + str(block) + ".img")
        with image.open("wb") as stream:
            stream.truncate(48 * 1024 * 1024)
        run("mke2fs", "-q", "-F", "-t", "ext4", "-b", block, "-I", "256", "-O", "^orphan_file",
            "-E", "lazy_itable_init=0,lazy_journal_init=0", *options, "-d", files or self.files, image)
        run("debugfs", "-w", "-R", "ea_set /target user.preserved original", image)
        return image

    def check_image(self, image):
        result = subprocess.run(["e2fsck", "-fn", str(image)], capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(b"original", run("debugfs", "-R", "ea_get /target user.preserved", image).stdout)

    def test_overwrite_and_metadata_persist_on_all_block_sizes(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                source = self.fixture("normal", block)
                output = self.work / ("written" + str(block) + ".img")
                run(self.harness, "normal", source, output, env=self.environment, timeout=30)
                self.check_image(output)
                expected = bytearray(self.payload)
                expected[17:5020] = b"\xc0\x3b\x39\x98" + b"m" * 4999
                self.assertEqual(run("debugfs", "-R", "cat /target", output).stdout, expected)

    def test_short_writes_beside_a_long_extent(self):
        files = self.work / "short-files"
        files.mkdir()
        (files / "target").write_bytes(self.payload)
        for size in (0, 16 * 1024 * 1024):
            with self.subTest(size=size):
                (files / "neighbor").write_bytes(b"n" * size)
                source = self.fixture(f"short-{size}", files=files)
                output = self.work / "short-output.img"
                result = run(self.harness, "short-writes", source, output, env=self.environment, timeout=45)
                print(result.stdout.decode().strip(), flush=True)
                self.check_image(output)

    def test_extent_claims_preserve_block_checks_at_group_and_page_boundaries(self):
        binary = self.work / "extent-claims"
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-access-control", "-ffunction-sections", "-Wl,--gc-sections",
            *(CORE / name for name in ("native.cpp", "write.cpp", "mapping.cpp", "xattr.cpp")),
            ROOT / "tests/ext4_extent_claims_harness.cpp", "-o", binary)
        run(binary, env=self.environment, timeout=30)

    def test_validation_reuses_checked_groups_only_inside_one_commit(self):
        files = self.work / "validation-files"
        directory = files / "modules"
        directory.mkdir(parents=True)
        (files / "target").write_bytes(self.payload)
        for index in range(256):
            (directory / f"lib{index:03}.dll").touch()
        os.link(directory / "lib000.dll", directory / "revisit")
        source = self.fixture("validation-groups", files=files, options=("-g", 2048, "-N", 512))
        output = self.work / "validation-result.img"
        result = run(self.harness, "validation-groups", source, output, env=self.environment, timeout=45)
        self.assertIn(b"checked inode groups, fresh allocations and corruption rejection passed", result.stdout)
        self.check_image(output)

    def test_journal_allocation_ranges_and_fragmented_fallback(self):
        source = (CORE / "write.cpp").read_text()
        start = source.index("bool bitmap_range_allocated(")
        (self.work / "bitmap_range.inc").write_text(source[start:source.index("\n}", start) + 2])
        start = source.index("uint32_t cached_group =", source.index("int WriteSession::validate_afterstate()"))
        (self.work / "journal_allocation.inc").write_text(source[start:source.index("uint64_t gdt_first", start)])
        binary = self.work / "journal-allocation"
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-I", self.work, ROOT / "tests/ext4_journal_allocation_harness.cpp",
            "-o", binary)
        run(binary, env=self.environment, timeout=15)

    def test_every_write_and_flush_cut_recovers_old_or_new_transaction(self):
        source = self.fixture("cuts")
        output = self.work / "recovered.img"
        result = run(self.harness, "cuts", source, output, env=self.environment, timeout=90)
        self.assertIn(b"failure latches verified", result.stdout)
        self.check_image(output)

    def test_large_write_uses_one_transaction_only_on_4k_and_recovers_with_default_limits(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                source = self.fixture("large", block)
                output = self.work / f"large-recovered-{block}.img"
                mode = "large-cuts" if block == 4096 else "large"
                result = run(self.harness, mode, source, output, env=self.environment, timeout=120)
                if mode == "large-cuts":
                    self.assertIn(b"failure latches verified", result.stdout)
                self.check_image(output)
                expected = self.payload[:17] + b"\xc0\x3b\x39\x98" + b"m" * (128 * 1024 - 21)
                self.assertEqual(run("debugfs", "-R", "cat /target", output).stdout, expected)

    def test_192k_growth_default_extended_and_32_block_space_fallback(self):
        files = self.work / "growth-files"
        files.mkdir()
        (files / "target").touch()
        (files / "filler").touch()
        source = self.fixture("growth", files=files, options=("-E", "packed_meta_blocks=1"))
        expected = bytearray(b"m" * (192 * 1024))
        expected[:4] = b"\xc0\x3b\x39\x98"
        expected[4::4096] = bytes(range(48))
        for mode in ("growth-default", "growth-cuts", "growth-enospc"):
            with self.subTest(mode=mode):
                if mode == "growth-enospc":
                    # Reserve all but 32 data blocks in this single-group image.
                    with source.open("rb") as stream:
                        stream.seek(1024 + 0x0c)
                        free = int.from_bytes(stream.read(4), "little")
                    run("debugfs", "-w", "-R", f"fallocate /filler 0 {free - 32 - 1}", source)
                    self.check_image(source)
                output = self.work / f"{mode}.img"
                result = run(self.harness, mode, source, output, env=self.environment, timeout=120)
                if mode == "growth-cuts":
                    self.assertIn(b"failure latches verified", result.stdout)
                self.check_image(output)
                length = 128 * 1024 if mode == "growth-enospc" else len(expected)
                self.assertEqual(run("debugfs", "-R", "cat /target", output).stdout, expected[:length])

    def test_sparse_overwrite_retries_e2big_as_32_then_31_blocks(self):
        files = self.work / "sparse-files"
        files.mkdir()
        with (files / "target").open("wb") as stream:
            stream.truncate(63 * 4096)
        source = self.fixture("sparse", files=files, options=("-E", "packed_meta_blocks=1"))
        output = self.work / "sparse-result.img"
        run(self.harness, "sparse-e2big", source, output, env=self.environment, timeout=30)
        self.check_image(output)
        expected = bytearray(b"m" * (63 * 4096))
        expected[:4] = b"\xc0\x3b\x39\x98"
        expected[4::4096] = bytes(range(63))
        self.assertEqual(run("debugfs", "-R", "cat /target", output).stdout, expected)

    def test_384k_growth_power_cuts_unaligned_tail_and_space_fallbacks(self):
        files = self.work / "growth384-files"
        files.mkdir()
        (files / "target").touch()
        (files / "filler").touch()
        expected = bytearray(b"m" * (384 * 1024))
        expected[:4] = b"\xc0\x3b\x39\x98"
        expected[4::4096] = bytes(range(96))
        for case in ("cuts", "unaligned", "enospc48", "enospc32", "enospc8"):
            with self.subTest(case=case):
                mode = "growth384-" + case
                source = self.fixture(mode, files=files, options=("-E", "packed_meta_blocks=1"))
                blocks = 96
                if case.startswith("enospc"):
                    blocks = int(case[6:])
                    with source.open("rb") as stream:
                        stream.seek(1024 + 0x0c)
                        free = int.from_bytes(stream.read(4), "little")
                    run("debugfs", "-w", "-R", f"fallocate /filler 0 {free - blocks - 1}", source)
                    self.check_image(source)
                output = self.work / f"{mode}.img"
                result = run(self.harness, mode, source, output, env=self.environment, timeout=120)
                if case == "cuts":
                    self.assertIn(b"failure latches verified", result.stdout)
                self.check_image(output)
                prefix = bytes(17) if case == "unaligned" else b""
                self.assertEqual(run("debugfs", "-R", "cat /target", output).stdout,
                                 prefix + expected[:blocks * 4096])

    def test_wide_log_and_checkpoint_short_writes_recover_with_default_limits(self):
        files = self.work / "wide-files"
        files.mkdir()
        (files / "target").write_bytes(b"x" * (128 * 1024))
        # Pack the metadata so both the journal and the 32 data blocks
        # occupy contiguous runs. Other fixtures retain fragmented logs.
        source = self.fixture("wide", files=files, options=("-E", "packed_meta_blocks=1"))
        output = self.work / "wide-recovered.img"
        result = run(self.harness, "wide-shorts", source, output, env=self.environment, timeout=60)
        self.assertIn(b"128 KiB log and checkpoint short writes recovered", result.stdout)
        self.check_image(output)
        expected = b"x" * 17 + b"\xc0\x3b\x39\x98" + b"m" * (128 * 1024 - 21)
        self.assertEqual(run("debugfs", "-R", "cat /target", output).stdout, expected)

    def test_oversized_reserved_inode_and_timestamp_requests_are_rejected(self):
        source = self.fixture("reject")
        output = self.work / "rejected.img"
        run(self.harness, "reject", source, output, env=self.environment, timeout=30)
        self.check_image(output)
        self.assertEqual(run("debugfs", "-R", "cat /target", output).stdout, self.payload)

    def test_short_inode_checkpoint_repairs_invalid_home_checksum(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                source = self.fixture("short-inode", block)
                output = self.work / ("repaired-inode" + str(block) + ".img")
                result = run(self.harness, "short-inode", source, output, env=self.environment, timeout=45)
                self.assertIn(b"torn home inode checksum repaired", result.stdout)
                self.check_image(output)

    def test_unsupported_flush_rejects_clean_open_without_writes(self):
        source = self.fixture("unsupported-flush")
        output = self.work / "unsupported-flush.img"
        result = run(self.harness, "unsupported-flush", source, output, env=self.environment, timeout=30)
        self.assertIn(b"zero writes and latched failure", result.stdout)
        self.assertEqual(output.read_bytes(), source.read_bytes())
        self.check_image(output)

    def test_cache_hits_checkpoint_invalidation_and_read_failure_quarantine(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                source = self.fixture("cache", block)
                output = self.work / f"cache-{block}-result.img"
                result = run(self.harness, "cache", source, output, env=self.environment, timeout=45)
                self.assertIn(b"50 warm file reads: zero device I/O", result.stdout)
                self.assertIn(b"100 small overwrites: zero device reads", result.stdout)
                self.assertIn(b"checkpoint invalidation and read-failure quarantine passed", result.stdout)
                self.check_image(output)


if __name__ == "__main__":
    unittest.main()
