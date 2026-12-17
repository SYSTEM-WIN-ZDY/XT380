# SPDX-License-Identifier: Apache-2.0
"""Exercise the first-party parser on independently formatted Linux images."""
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"


def command(*arguments, **options):
    return subprocess.run([str(arg) for arg in arguments], check=True, capture_output=True, **options)


def crc32c(data, seed=0xffffffff):
    for value in data:
        seed ^= value
        for _ in range(8):
            seed = (seed >> 1) ^ (0x82f63b78 if seed & 1 else 0)
    return seed


class NativeExt4Tests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(tool):
                raise unittest.SkipTest(f"{tool} is required for real ext4 parser tests")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-native-ext4-")
        cls.work = Path(cls.temporary.name)
        cls.harness = cls.work / "native-ext4-harness"
        command("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", CORE / "native.cpp",
                ROOT / "tests/native_ext4_harness.cpp", "-o", cls.harness)
        cls.files = cls.work / "root"
        cls.files.mkdir()
        (cls.files / "nested").mkdir()
        cls.payload = bytes((index * 73 + 19) % 256 for index in range(37017))
        (cls.files / "nested/payload").write_bytes(cls.payload)
        (cls.files / "empty").touch()
        (cls.files / "中文目录").mkdir()
        (cls.files / "中文目录/名字.txt").write_text("native ext4\n", encoding="utf-8")
        (cls.files / "shortlink").symlink_to("nested/payload")
        cls.long_target = "/" + "component/" * 12 + "target"
        (cls.files / "longlink").symlink_to(cls.long_target)
        os.link(cls.files / "nested/payload", cls.files / "hardlink")
        sparse = cls.files / "sparse"
        with sparse.open("wb") as stream:
            stream.seek(8192)
            stream.write(b"tail")
            stream.truncate(16391)
        # Many separated ranges force a non-root extent block even on small
        # fixtures. The data generator and mke2fs are independent of our reader.
        fragmented = cls.files / "fragmented"
        with fragmented.open("wb") as stream:
            for index in range(24):
                stream.seek(index * 8192)
                stream.write(bytes([index + 1]) * 1024)
            stream.truncate(24 * 8192)
        cls.fragmented = fragmented.read_bytes()
        # Initialized runs larger than the old 128 KiB limit, separated by
        # holes so that a transfer must honor the selected extent boundary.
        wide = cls.files / "wide-extents"
        pattern = bytes(range(1, 252)) * 3072
        with wide.open("wb") as stream:
            for index in range(7):
                stream.seek(index * 1024 * 1024)
                stream.write(pattern[index:])
        cls.wide = wide.read_bytes()
        cls.images = {}
        for block in (1024, 2048, 4096):
            image = cls.work / f"ext4-{block}.img"
            cls.make_image(image, block)
            cls.images[block] = image

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    @classmethod
    def make_image(cls, image, block, features=None):
        with image.open("wb") as stream:
            stream.truncate(48 * 1024 * 1024)
        arguments = ["mke2fs", "-q", "-F", "-t", "ext4", "-b", str(block), "-I", "256", "-O",
                     features or "^orphan_file", "-E", "lazy_itable_init=0,lazy_journal_init=0",
                     "-d", cls.files, image]
        try:
            command(*arguments)
        except subprocess.CalledProcessError as error:
            # Older mke2fs predates orphan_file and cannot even disable it.
            # Its default already omits that feature; retain every other flag.
            feature_index = arguments.index("-O") + 1
            selected = arguments[feature_index].split(",")
            if b"Invalid filesystem option set:" not in error.stderr or "^orphan_file" not in selected:
                raise
            selected.remove("^orphan_file")
            if selected:
                arguments[feature_index] = ",".join(selected)
            else:
                del arguments[feature_index - 1:feature_index + 1]
            command(*arguments)
        command("e2fsck", "-fn", image)

    def run_reader(self, image, action, *arguments, check=True):
        # The Codex sandbox traces child processes; LeakSanitizer cannot attach
        # there. Address/UB checking remains enabled. The parser allocates none.
        environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                           UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        return subprocess.run([str(self.harness), str(image), action, *map(str, arguments)],
                              capture_output=True, check=check, timeout=15, env=environment)

    def mutate(self, name, change, block=4096, checksum=True):
        image = self.work / name
        shutil.copyfile(self.images[block], image)
        with image.open("r+b") as stream:
            stream.seek(1024)
            superblock = bytearray(stream.read(1024))
            change(superblock)
            if checksum:
                struct.pack_into("<I", superblock, 1020, crc32c(superblock[:1020]))
            stream.seek(1024)
            stream.write(superblock)
        return image

    def test_real_block_sizes_file_data_names_links_and_zero_reads(self):
        for block, image in self.images.items():
            with self.subTest(block_size=block):
                before = hashlib.sha256(image.read_bytes()).digest()
                self.assertEqual(self.run_reader(image, "mount").stdout.strip(), b"0")
                self.assertEqual(self.run_reader(image, "cat", "/nested/payload").stdout, self.payload)
                self.assertEqual(self.run_reader(image, "read", "/nested/payload", 79, 17001).stdout,
                                 self.payload[79:79 + 17001])
                self.assertEqual(self.run_reader(image, "cat", "/hardlink").stdout, self.payload)
                self.assertEqual(self.run_reader(image, "cat", "/shortlink").stdout, b"nested/payload")
                self.assertEqual(self.run_reader(image, "cat", "/longlink").stdout, self.long_target.encode())
                self.assertEqual(self.run_reader(image, "cat", "/sparse").stdout,
                                 bytes(8192) + b"tail" + bytes(8195))
                self.assertEqual(self.run_reader(image, "cat", "/fragmented").stdout, self.fragmented)
                for path in ("/nested/payload", "/sparse", "/fragmented", "/shortlink", "/longlink"):
                    self.assertEqual(self.run_reader(image, "batch-cat", path).stdout,
                                     self.run_reader(image, "cat", path).stdout)
                self.assertEqual(self.run_reader(image, "batch-cat", "/nested/payload", 79, 17001).stdout,
                                 self.payload[79:79 + 17001])
                self.assertEqual(self.run_reader(image, "cat", "/中文目录/名字.txt").stdout, b"native ext4\n")
                self.assertIn("中文目录", self.run_reader(image, "list", "/").stdout.decode().splitlines())
                self.assertEqual(hashlib.sha256(image.read_bytes()).digest(), before)

    def test_short_device_read_is_an_io_error(self):
        image = self.images[4096]
        self.assertEqual(self.run_reader(image, "fail-read", "/nested/payload").stdout.strip(), b"-5")

    def test_large_reads_preserve_extent_boundaries_and_allow_larger_device_io(self):
        for block, image in self.images.items():
            with self.subTest(block_size=block):
                # Start unaligned inside an extent, cross holes, and request
                # more than the file contains. Every returned byte must agree
                # with the independently staged sparse input.
                offset = 211
                result = self.run_reader(image, "batch-cat", "/wide-extents", offset, len(self.wide) + block)
                self.assertEqual(result.stdout, self.wide[offset:])
                largest = int(result.stderr.strip())
                self.assertGreater(largest, 128 * 1024)
                self.assertLessEqual(largest, 1024 * 1024)

    def test_checksummed_legacy_directory_entries_without_filetype(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                image = self.work / f"no-filetype-{block}.img"
                self.make_image(image, block, "^orphan_file,^filetype")
                before = hashlib.sha256(image.read_bytes()).digest()
                self.assertIn("nested", self.run_reader(image, "list", "/").stdout.decode().splitlines())
                self.assertEqual(self.run_reader(image, "cat", "/nested/payload").stdout, self.payload)
                self.assertEqual(hashlib.sha256(image.read_bytes()).digest(), before)

    def test_indexed_directory_is_enumerated_with_metadata_checksums(self):
        directory = self.files / "indexed"
        directory.mkdir()
        try:
            expected = {f"entry-{number:04}.txt" for number in range(700)}
            for name in expected:
                (directory / name).write_bytes(b"directory payload")
            for suffix, features in (("typed", "^orphan_file"), ("legacy", "^orphan_file,^filetype")):
                with self.subTest(format=suffix):
                    image = self.work / f"indexed-{suffix}.img"
                    self.make_image(image, 1024, features)
                    checked = subprocess.run(["e2fsck", "-fyD", str(image)], capture_output=True)
                    self.assertIn(checked.returncode, (0, 1), checked.stderr)
                    flags = int(self.run_reader(image, "stat", "/indexed").stdout.split()[-1])
                    self.assertTrue(flags & 0x1000, "fixture must actually contain an indexed directory")
                    self.assertEqual(set(self.run_reader(image, "list", "/indexed").stdout.decode().splitlines()),
                                     expected | {".", ".."})
                    self.assertEqual(self.run_reader(image, "cat", "/indexed/entry-0699.txt").stdout,
                                     b"directory payload")
        finally:
            shutil.rmtree(directory)

    def test_unwritten_allocated_ranges_return_zeros(self):
        image = self.work / "unwritten.img"
        shutil.copyfile(self.images[4096], image)
        command("debugfs", "-w", "-R", "fallocate /empty 0 15", image)
        command("debugfs", "-w", "-R", "set_inode_field /empty size 65536", image)
        command("e2fsck", "-fn", image)
        self.assertEqual(self.run_reader(image, "cat", "/empty").stdout, bytes(65536))
        self.assertEqual(self.run_reader(image, "batch-cat", "/empty").stdout, bytes(65536))

    def inode_offset(self, image, path):
        number = int(self.run_reader(image, "stat", path).stdout.split()[0])
        raw = image.read_bytes()
        superblock = raw[1024:2048]
        block = 1024 << struct.unpack_from("<I", superblock, 24)[0]
        per_group = struct.unpack_from("<I", superblock, 40)[0]
        inode_size = struct.unpack_from("<H", superblock, 88)[0]
        group = (number - 1) // per_group
        descriptor_size = struct.unpack_from("<H", superblock, 254)[0]
        descriptor = (2 if block == 1024 else 1) * block + group * descriptor_size
        table = struct.unpack_from("<I", raw, descriptor + 8)[0]
        return number, table * block + ((number - 1) % per_group) * inode_size, inode_size

    def rewrite_inode(self, image, path, change):
        number, position, size = self.inode_offset(image, path)
        with image.open("r+b") as stream:
            stream.seek(1024)
            superblock = stream.read(1024)
            stream.seek(position)
            inode = bytearray(stream.read(size))
            change(inode)
            generation = struct.unpack_from("<I", inode, 100)[0]
            inode[124:126] = bytes(2)
            inode[130:132] = bytes(2)
            seed = crc32c(struct.pack("<II", number, generation), crc32c(superblock[104:120]))
            checksum = crc32c(inode, seed)
            struct.pack_into("<H", inode, 124, checksum & 0xffff)
            struct.pack_into("<H", inode, 130, checksum >> 16)
            stream.seek(position)
            stream.write(inode)

    def test_invalid_extent_structure_with_valid_inode_checksum_is_rejected(self):
        changes = {
            "depth": lambda inode: struct.pack_into("<H", inode, 46, 6),
            "entry-count": lambda inode: struct.pack_into("<H", inode, 42, 65535),
            "maximum": lambda inode: struct.pack_into("<H", inode, 44, 65535),
            "child-block": lambda inode: struct.pack_into("<I", inode, 56, 0xffffffff),
        }
        for name, change in changes.items():
            with self.subTest(extent=name):
                image = self.work / f"bad-extent-{name}.img"
                shutil.copyfile(self.images[4096], image)
                self.rewrite_inode(image, "/fragmented", change)
                result = self.run_reader(image, "cat", "/fragmented", check=False)
                self.assertEqual(result.returncode, 4)
                self.assertIn(b"-117", result.stderr)

    def test_zero_length_directory_record_with_valid_checksum_is_rejected(self):
        image = self.work / "bad-directory-structure.img"
        shutil.copyfile(self.images[4096], image)
        number, offset, size = self.inode_offset(image, "/")
        with image.open("r+b") as stream:
            stream.seek(1024)
            superblock = stream.read(1024)
            stream.seek(offset)
            inode = stream.read(size)
            root_block = struct.unpack_from("<I", inode, 60)[0]
            stream.seek(root_block * 4096)
            directory = bytearray(stream.read(4096))
            struct.pack_into("<H", directory, 4, 0)
            generation = struct.unpack_from("<I", inode, 100)[0]
            seed = crc32c(struct.pack("<II", number, generation), crc32c(superblock[104:120]))
            struct.pack_into("<I", directory, 4092, crc32c(directory[:-12], seed))
            stream.seek(root_block * 4096)
            stream.write(directory)
        result = self.run_reader(image, "list", "/", check=False)
        self.assertEqual(result.returncode, 4)
        self.assertIn(b"-117", result.stderr)

    def test_checksum_valid_inode_sizes_cannot_force_unbounded_metadata_walks(self):
        image = self.work / "oversized-directory.img"
        shutil.copyfile(self.images[4096], image)
        def enlarge_directory(inode):
            struct.pack_into("<I", inode, 4, 64 * 1024 * 1024)
        self.rewrite_inode(image, "/", enlarge_directory)
        self.assertEqual(self.run_reader(image, "mount").stdout.strip(), b"-117")

        image = self.work / "unsupported-logical-size.img"
        shutil.copyfile(self.images[4096], image)
        def enlarge_file(inode):
            struct.pack_into("<I", inode, 4, 0)
            struct.pack_into("<I", inode, 108, 1 << 20)
        self.rewrite_inode(image, "/nested/payload", enlarge_file)
        result = self.run_reader(image, "stat", "/nested/payload", check=False)
        self.assertEqual(result.returncode, 3)
        self.assertIn(b"-27", result.stderr)

    def test_clean_extents_without_metadata_checksums_and_legacy_block_maps(self):
        for name, features in (("unchecked", "^metadata_csum,^64bit,^orphan_file"),
                               ("legacy", "none,filetype,sparse_super,large_file,ext_attr")):
            with self.subTest(features=features):
                image = self.work / f"{name}.img"
                self.make_image(image, 1024, features)
                self.assertEqual(self.run_reader(image, "mount").stdout.strip(), b"0")
                self.assertEqual(self.run_reader(image, "cat", "/nested/payload").stdout, self.payload)
                self.assertEqual(self.run_reader(image, "cat", "/fragmented").stdout, self.fragmented)

    def test_corrupt_or_unsupported_superblocks_are_rejected_without_writes(self):
        changes = {
            "needs-recovery": lambda data: struct.pack_into("<I", data, 96,
                                                            struct.unpack_from("<I", data, 96)[0] | 4),
            "mmp": lambda data: struct.pack_into("<I", data, 96,
                                                struct.unpack_from("<I", data, 96)[0] | 0x100),
            "inline": lambda data: struct.pack_into("<I", data, 96,
                                                   struct.unpack_from("<I", data, 96)[0] | 0x8000),
            "dirty": lambda data: struct.pack_into("<H", data, 58, 0),
            "orphan": lambda data: struct.pack_into("<I", data, 232, 12),
            "geometry": lambda data: struct.pack_into("<I", data, 40, 0),
            "inode-size": lambda data: struct.pack_into("<H", data, 88, 12),
            "descriptor-size": lambda data: struct.pack_into("<H", data, 254, 8192),
        }
        for name, change in changes.items():
            with self.subTest(case=name):
                image = self.mutate(name + ".img", change)
                before = hashlib.sha256(image.read_bytes()).digest()
                self.assertNotEqual(self.run_reader(image, "mount").stdout.strip(), b"0")
                self.assertEqual(hashlib.sha256(image.read_bytes()).digest(), before)
        image = self.mutate("bad-checksum.img", lambda data: data.__setitem__(104, data[104] ^ 1), checksum=False)
        self.assertEqual(self.run_reader(image, "mount").stdout.strip(), b"-117")

    def test_metadata_checksum_detects_inode_bitmap_inode_and_directory_damage(self):
        block = 4096
        original = self.images[block].read_bytes()
        descriptor = original[block:block + 64]
        bitmap = struct.unpack_from("<I", descriptor, 4)[0]
        table = struct.unpack_from("<I", descriptor, 8)[0]
        root = original[table * block + 256:table * block + 512]
        root_data = struct.unpack_from("<I", root, 60)[0]
        changes = {"group": block + 12, "bitmap": bitmap * block,
                   "inode": table * block + 256 + 4, "directory": root_data * block + 9}
        for name, offset in changes.items():
            with self.subTest(metadata=name):
                image = self.work / ("damage-" + name + ".img")
                shutil.copyfile(self.images[block], image)
                with image.open("r+b") as stream:
                    stream.seek(offset)
                    byte = stream.read(1)
                    stream.seek(offset)
                    stream.write(bytes([byte[0] ^ 1]))
                action = "list" if name == "directory" else "mount"
                result = self.run_reader(image, action, "/", check=False)
                if action == "mount":
                    self.assertEqual(result.stdout.strip(), b"-117")
                else:
                    self.assertEqual(result.returncode, 4)
                    self.assertIn(b"-117", result.stderr)


if __name__ == "__main__":
    unittest.main()
