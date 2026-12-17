# SPDX-License-Identifier: Apache-2.0
"""Linux format and recovery checks for original extent/indirect mutation code."""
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


class NativeExt4MappingFixture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for command in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(command):
                raise unittest.SkipTest(command + " is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-mapping-")
        cls.work = Path(cls.temporary.name)
        cls.harness = cls.work / "mapping"
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            *(CORE / source for source in ("native.cpp", "journal.cpp", "write.cpp", "directory_index.cpp", "directory_hash.cpp", "mapping.cpp", "orphan.cpp", "xattr.cpp", "namespace.cpp")),
            ROOT / "tests/native_ext4_mapping_harness.cpp", "-o", cls.harness)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.root = cls.work / "root"
        cls.root.mkdir()
        (cls.root / "target").touch()

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def fixture(self, block, name, legacy=False):
        image = self.work / f"{name}-{block}.img"
        with image.open("wb") as output:
            output.truncate(16 * 1024 * 1024)
        features = "^orphan_file" + (",^extent,^64bit" if legacy else "")
        run("mke2fs", "-q", "-F", "-t", "ext4", "-b", block, "-I", "256", "-O", features,
            "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", self.root, image)
        return image

    def invoke(self, mode, count, image, output, depth=0):
        return run(self.harness, mode, count, image, output, depth, env=self.environment, timeout=240)

    def check(self, image):
        run("e2fsck", "-fn", image, timeout=30)

    def orphan_fixture(self, high_inode=False):
        """An fsck-verified file with one data block in each of 20 groups."""
        image = self.work / ("orphan-high-inode.img" if high_inode else "orphan-groups.img")
        root = self.root
        if high_inode:
            root = self.work / "high-inode-root"
            root.mkdir(exist_ok=True)
            for number in range(300):
                (root / f"a{number:03d}").touch()
            (root / "target").touch()
        with image.open("wb") as output:
            output.truncate(24 * 1024 * 1024)
        run("mke2fs", "-q", "-F", "-t", "ext4", "-b", 1024, "-g", 1024, "-I", 256,
            "-O", "^orphan_file", "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", root, image)
        raw = image.read_bytes()
        superblock = raw[1024:2048]
        u16 = lambda b, o: struct.unpack_from("<H", b, o)[0]
        u32 = lambda b, o: struct.unpack_from("<I", b, o)[0]
        block = 1024
        first, blocks_per_group = u32(superblock, 20), u32(superblock, 32)
        groups = (u32(superblock, 4) - first + blocks_per_group - 1) // blocks_per_group
        descriptor_size = u16(superblock, 254)
        table_blocks = (u32(superblock, 40) * u16(superblock, 88) + block - 1) // block
        gdt = (first + 1) * block
        protected = set()

        def power(number, base):
            if not number:
                return False
            while number % base == 0:
                number //= base
            return number == 1

        for group in range(groups):
            descriptor = raw[gdt + group * descriptor_size:gdt + (group + 1) * descriptor_size]
            protected.update((u32(descriptor, 0), u32(descriptor, 4)))
            protected.update(range(u32(descriptor, 8), u32(descriptor, 8) + table_blocks))
            if group in (0, 1) or any(power(group, base) for base in (3, 5, 7)):
                start = first + group * blocks_per_group
                count = 1 + (groups * descriptor_size + block - 1) // block + u16(superblock, 206)
                protected.update(range(start, start + count))
        points, commands = [], []
        for group in range(groups):
            descriptor = raw[gdt + group * descriptor_size:gdt + (group + 1) * descriptor_size]
            bitmap = raw[u32(descriptor, 0) * block:(u32(descriptor, 0) + 1) * block]
            uninitialized = u16(descriptor, 18) & 2
            for bit in range(blocks_per_group):
                physical = first + group * blocks_per_group + bit
                if physical in protected or (not uninitialized and bitmap[bit // 8] & (1 << (bit % 8))):
                    continue
                commands.extend((f"bmap /target {len(points) * 2} {physical}", f"setb {physical}"))
                points.append(physical)
                break
            if len(points) == 20:
                break
        self.assertEqual(len(points), 20)
        size = 0x100000001 if high_inode else 39 * block
        commands.extend((f"set_inode_field /target size {size}", "set_inode_field /target blocks 40"))
        script = self.work / "orphan.commands"
        script.write_text("\n".join(commands) + "\n")
        run("debugfs", "-w", "-f", script, image)
        with image.open("r+b") as output:
            for index, physical in enumerate(points):
                output.seek(physical * block)
                output.write(bytes([(index * 2 * 13 + 97) % 256]) * block)
        # debugfs direct map insertion deliberately leaves summary counters
        # and lazy-group flags for the independent Linux checker to rebuild.
        repaired = subprocess.run(["e2fsck", "-fy", str(image)], capture_output=True)
        self.assertIn(repaired.returncode, (0, 1), repaired.stdout + repaired.stderr)
        self.check(image)
        return image



class NativeExt4MappingTests(NativeExt4MappingFixture):
    def test_extent_split_depth_two_and_prune_at_all_block_sizes(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                capacity = (block - 12) // 12
                source = self.fixture(block, "depth")
                grown = self.work / f"grown-{block}.img"
                self.invoke("extent", capacity * 3, source, grown, 2)
                self.check(grown)
                # Linux independently reads the external trees and checks all
                # allocation counts and metadata checksum tails above.
                stat = run("debugfs", "-R", "stat /target", grown).stdout
                self.assertIn(b"EXTENTS:", stat)
                shrunk = self.work / f"shrunk-{block}.img"
                self.invoke("truncate", 0, grown, shrunk)
                self.check(shrunk)

    def test_legacy_direct_single_double_triple_and_free(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                source = self.fixture(block, "legacy", legacy=True)
                grown = self.work / f"legacy-grown-{block}.img"
                self.invoke("legacy", 0, source, grown)
                self.check(grown)
                shrunk = self.work / f"legacy-shrunk-{block}.img"
                self.invoke("truncate", 0, grown, shrunk)
                self.check(shrunk)

    def test_imported_unwritten_extent_conversion_zeroes_remaining_holes(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                source = self.fixture(block, "unwritten")
                run("debugfs", "-w", "-R", "fallocate /target 0 19", source)
                run("debugfs", "-w", "-R", f"set_inode_field /target size {20 * block}", source)
                self.check(source)
                grown = self.work / f"unwritten-grown-{block}.img"
                self.invoke("extent", 8, source, grown, 1)
                self.check(grown)

    def test_every_io_prefix_during_root_promotion_and_leaf_split(self):
        block = 1024
        for count, depth in ((4, 0), ((block - 12) // 12, 1)):
            with self.subTest(count=count):
                source = self.fixture(block, f"cut-{count}")
                prepared = self.work / f"prepared-{count}.img"
                self.invoke("extent", count, source, prepared, depth)
                output = self.work / f"cuts-{count}.img"
                self.invoke("cuts", count, prepared, output)
                self.check(output)
                for image in self.work.glob(output.name + "-*"):
                    self.check(image)
                    image.unlink()

    def test_every_io_prefix_during_legacy_indirect_allocation(self):
        source = self.fixture(1024, "legacy-cuts", legacy=True)
        for logical in (0, 12, 12 + 256, 12 + 256 + 256 * 256):
            with self.subTest(logical=logical):
                self.invoke("legacycuts", 0, source, self.work / "legacy-cuts.img", logical)
                self.check(self.work / "legacy-cuts.img")


if __name__ == "__main__":
    unittest.main()
