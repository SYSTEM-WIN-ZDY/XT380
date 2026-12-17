# SPDX-License-Identifier: Apache-2.0
"""Real-format allocator/truncate tests and exhaustive durable I/O cut checks."""
import os
from pathlib import Path
import shutil
import struct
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


def crc32c(data, state=0xffffffff):
    for value in data:
        state ^= value
        for _ in range(8):
            state = (state >> 1) ^ (0x82f63b78 if state & 1 else 0)
    return state


class NativeExt4MutationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for name in ("clang++", "mke2fs", "e2fsck", "debugfs"):
            if not shutil.which(name):
                raise unittest.SkipTest(name + " is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-mutations-")
        cls.work = Path(cls.temporary.name)
        cls.harness = cls.work / "mutations"
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", CORE / "native.cpp",
            CORE / "journal.cpp", CORE / "write.cpp", CORE / "directory_index.cpp", CORE / "directory_hash.cpp", CORE / "mapping.cpp", CORE / "orphan.cpp", CORE / "xattr.cpp", CORE / "attributes.cpp", CORE / "namespace.cpp", ROOT / "tests/native_ext4_mutations_harness.cpp",
            "-o", cls.harness)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.root = cls.work / "root"
        cls.root.mkdir()
        (cls.root / "target").write_bytes(bytes((i * 73 + 11) % 256 for i in range(12000)))
        (cls.root / "filler").write_bytes(b"")

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def fixture(self, block, name, megabytes=16, *, mkfs_options=(), trim_blocks=0):
        image = self.work / f"{name}-{block}.img"
        with image.open("wb") as output:
            output.truncate(megabytes * 1024 * 1024 - trim_blocks * block)
        run("mke2fs", "-q", "-F", "-t", "ext4", "-b", block, "-I", "256", "-O", "^orphan_file",
            "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", self.root, *mkfs_options, image)
        return image

    def test_growth_sparse_holes_and_truncate_do_not_disclose_old_bytes(self):
        for block in (1024, 2048, 4096):
            for operation in ("grow", "shrink"):
                with self.subTest(block=block, operation=operation):
                    image = self.fixture(block, "normal" + operation)
                    output = self.work / "normal-result.img"
                    result = run(self.harness, "normal", operation, image, output,
                                 env=self.environment, timeout=90)
                    self.assertIn(b"persistence passed", result.stdout)

    def test_every_growth_and_truncate_io_cut_recovers_with_linux_fsck(self):
        for block in (1024, 2048, 4096):
            for operation in ("grow", "shrink"):
                with self.subTest(block=block, operation=operation):
                    image = self.fixture(block, "cuts" + operation)
                    result = run(self.harness, "cuts", operation, image, self.work / "cut-result.img",
                                 env=self.environment, timeout=180)
                    self.assertIn(b"four persistence models passed fsck", result.stdout)

    def test_torn_superblock_group_descriptor_and_inode_checkpoint_recover(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                image = self.fixture(block, "torn")
                result = run(self.harness, "torn", "grow", image, self.work / "torn-result.img",
                             env=self.environment, timeout=60)
                self.assertIn(b"checkpoints recovered", result.stdout)

    def test_uninitialized_block_group_bitmap_is_initialized_in_the_transaction(self):
        # Keep the journal in group 0, then explicitly mark the still unused
        # group 1 bitmap lazy. Some mkfs versions eagerly initialize it even
        # without allocating data there. Linux independently checks the final
        # fixture before the production writer sees it.
        image = self.fixture(1024, "lazy-group", megabytes=24,
                             mkfs_options=("-N", "1024", "-J", "size=1,location=4096"))
        raw = image.read_bytes()
        block = 1024
        gdt = 2 * block
        descriptor_size = int.from_bytes(raw[1024 + 0xfe:1024 + 0x100], "little")
        free = int.from_bytes(raw[gdt + 0xc:gdt + 0xe], "little")
        self.assertGreater(free, 0)
        run("debugfs", "-w", "-R", f"fallocate /filler 0 {free - 1}", image)
        raw = bytearray(image.read_bytes())
        self.assertEqual(int.from_bytes(raw[gdt + 0xc:gdt + 0xe], "little"), 0)
        self.assertTrue(struct.unpack_from("<I", raw, 1024 + 0x64)[0] & 0x400)
        descriptor_offset = gdt + descriptor_size
        descriptor = raw[descriptor_offset:descriptor_offset + descriptor_size]
        flags = struct.unpack_from("<H", descriptor, 0x12)[0]
        struct.pack_into("<H", descriptor, 0x12, flags | 2)
        struct.pack_into("<H", descriptor, 0x1e, 0)
        incompatible = struct.unpack_from("<I", raw, 1024 + 0x60)[0]
        seed = (struct.unpack_from("<I", raw, 1024 + 0x270)[0] if incompatible & 0x2000
                else crc32c(raw[1024 + 0x68:1024 + 0x78]))
        checksum = crc32c(descriptor, crc32c(struct.pack("<I", 1), seed))
        struct.pack_into("<H", descriptor, 0x1e, checksum & 0xffff)
        raw[descriptor_offset:descriptor_offset + descriptor_size] = descriptor
        image.write_bytes(raw)
        self.assertTrue(int.from_bytes(raw[gdt + descriptor_size + 0x12:gdt + descriptor_size + 0x14], "little") & 2)
        run("e2fsck", "-fn", image)
        result = run(self.harness, "normal", "grow", image, self.work / "initialized-group.img",
                     env=self.environment, timeout=60)
        self.assertIn(b"persistence passed", result.stdout)
        result = run(self.harness, "cuts", "grow", image, self.work / "lazy-cut-result.img",
                     env=self.environment, timeout=180)
        self.assertIn(b"four persistence models passed fsck", result.stdout)
        raw = (self.work / "initialized-group.img").read_bytes()
        self.assertFalse(int.from_bytes(raw[gdt + descriptor_size + 0x12:gdt + descriptor_size + 0x14], "little") & 2)

    def test_first_free_word_boundary_and_short_tail_need_no_old_data_reads(self):
        # The only free run starts at bit 31 of a bitmap word, crosses a full
        # word and ends at bit 28 of the short final word in the only group.
        block, remaining = 4096, 62
        image = self.fixture(block, "tail", trim_blocks=3)
        count = image.stat().st_size // block
        with image.open("rb") as source:
            source.seek(1024 + 0xc)
            free = int.from_bytes(source.read(4), "little")
        run("debugfs", "-w", "-R", f"fallocate /filler 0 {free - remaining - 1}", image)
        with image.open("rb") as source:
            source.seek(block)
            source.seek(int.from_bytes(source.read(4), "little") * block)
            bitmap = source.read(block)
        expected = list(range(count - remaining, count))
        self.assertEqual([i for i in range(count) if not bitmap[i // 8] & (1 << (i % 8))], expected)
        output = self.work / "allocated.img"
        run(self.harness, "allocate", "grow", image, output, env=self.environment, timeout=60)
        allocated = run("debugfs", "-R", "blocks /fresh", output).stdout.split()
        self.assertEqual(list(map(int, allocated)), expected)
        self.assertEqual(run("debugfs", "-R", "cat /fresh", output).stdout,
                         b"".join(bytes([i + 1]) * block for i in range(remaining)))

    def test_bitmap_count_and_padding_are_checked_independently(self):
        block = 4096
        image = self.fixture(block, "bad-bitmap", trim_blocks=3)
        raw = image.read_bytes()
        count = struct.unpack_from("<I", raw, 1024 + 4)[0]
        per_group = struct.unpack_from("<I", raw, 1024 + 0x20)[0]
        self.assertLess(count, per_group)
        self.assertEqual(count % 8, 5)
        self.assertTrue(struct.unpack_from("<I", raw, 1024 + 0x64)[0] & 0x400)
        features = struct.unpack_from("<I", raw, 1024 + 0x60)[0]
        seed = (struct.unpack_from("<I", raw, 1024 + 0x270)[0] if features & 0x2000
                else crc32c(raw[1024 + 0x68:1024 + 0x78]))
        width = struct.unpack_from("<H", raw, 1024 + 0xfe)[0] if features & 0x80 else 32
        start = struct.unpack_from("<I", raw, block)[0] * block
        original = raw[start:start + block]
        free = next(i for i in reversed(range(count)) if not original[i // 8] & (1 << (i % 8)))
        # A zero in the high tail of the last byte can cancel a missing free
        # bit if the validator only counts zeroes over the rounded-up length.
        for flips in ((free,), (count,), (block * 8 - 1,), (free, count)):
            with self.subTest(flips=flips):
                bitmap = bytearray(original)
                for bit in flips:
                    bitmap[bit // 8] ^= 1 << (bit % 8)
                descriptor = bytearray(raw[block:block + width])
                checksum = crc32c(bitmap[:per_group // 8], seed)
                struct.pack_into("<H", descriptor, 0x18, checksum & 0xffff)
                if width >= 64:
                    struct.pack_into("<H", descriptor, 0x38, checksum >> 16)
                struct.pack_into("<H", descriptor, 0x1e, 0)
                checksum = crc32c(descriptor, crc32c(struct.pack("<I", 0), seed))
                struct.pack_into("<H", descriptor, 0x1e, checksum & 0xffff)
                with image.open("r+b") as output:
                    output.seek(block)
                    output.write(descriptor)
                    output.seek(start)
                    output.write(bitmap)
                run(self.harness, "bad-bitmap", "grow", image, self.work / "unused.img",
                    env=self.environment, timeout=60)

    def test_enospc_abandons_prepared_transaction_without_device_writes(self):
        image = self.fixture(4096, "full")
        info = run("debugfs", "-R", "stats", image).stdout.decode()
        free = int(next(line.split(":", 1)[1] for line in info.splitlines() if line.startswith("Free blocks:")))
        run("debugfs", "-w", "-R", f"fallocate /filler 0 {free - 1}", image)
        run("e2fsck", "-fn", image)
        result = run(self.harness, "enospc", "grow", image, self.work / "full-result.img",
                     env=self.environment, timeout=60)
        self.assertIn(b"zero device writes", result.stdout)


if __name__ == "__main__":
    unittest.main()
