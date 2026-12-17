# SPDX-License-Identifier: Apache-2.0
"""Large writable ext4 fixtures with bounded sparse host I/O and Linux oracles."""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest

from ext4_sparse_image import Ext4Metadata, apply_overlay, pread_exact, sparse_fingerprint


ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"
GIB = 1024 * 1024 * 1024
PHYSICAL_BUDGET = 256 * 1024 * 1024


def run(*arguments, timeout=120, allowed=(0,), **options):
    result = subprocess.run(list(map(str, arguments)), capture_output=True, timeout=timeout, **options)
    if result.returncode not in allowed:
        raise AssertionError(f"{arguments}: {result.returncode}\n"
                             f"{result.stdout.decode(errors='replace')}\n{result.stderr.decode(errors='replace')}")
    return result


class NativeExt4LargeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(tool):
                raise unittest.SkipTest(tool + " is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-ext4-large-")
        cls.work = Path(cls.temporary.name)
        cls.harness = cls.work / "large"
        units = ("native", "journal", "write", "directory_index", "directory_hash", "mapping", "orphan",
                 "xattr", "attributes", "namespace")
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            *(CORE / (name + ".cpp") for name in units), ROOT / "tests/native_ext4_large_harness.cpp",
            "-o", cls.harness)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.cross = cls.fixture("cross-32GiB", 32 * GIB, cross=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    @classmethod
    def debug(cls, image, commands):
        script = cls.work / "fixture.commands"
        script.write_text("\n".join(commands) + "\n")
        result = run("debugfs", "-w", "-f", script, image)
        # debugfs can return zero after a command-level failure.
        for marker in (b"Could not allocate", b"File not found", b"Usage:", b"while allocating"):
            if marker in result.stderr:
                raise AssertionError(result.stdout + result.stderr)

    @classmethod
    def check(cls, image, repair=False):
        result = run("e2fsck", "-fy" if repair else "-fn", image,
                     allowed=(0, 1) if repair else (0,), timeout=120)
        if repair:
            run("e2fsck", "-fn", image, timeout=120)
        return result

    @classmethod
    def fixture(cls, name, size, cross=False, checksums=True):
        image = cls.work / (name + ".img")
        with image.open("xb") as stream:
            stream.truncate(size)
        features = "^orphan_file,^resize_inode" + ("" if checksums else ",^metadata_csum,^uninit_bg")
        # Low inode density is deliberate. A default 1 TiB mkfs would otherwise
        # initialize many GiB of inode tables, despite the sparse file itself.
        run("mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-I", "256", "-N", "4096",
            "-J", "size=4", "-O", features, "-E", "lazy_itable_init=0,lazy_journal_init=0", image)
        with Ext4Metadata(image) as metadata:
            if cross:
                cls.assert_greater(metadata.groups, 139)
                cls.seed_boundary(image, metadata)
        cls.check(image)
        proof = sparse_fingerprint(image, PHYSICAL_BUDGET)
        if proof["allocated_bytes"] > PHYSICAL_BUDGET:
            raise AssertionError(proof)
        print(f"large fixture {name}: {size} logical bytes / {proof['allocated_bytes']} allocated bytes", flush=True)
        return image

    @staticmethod
    def assert_greater(actual, expected):
        if actual <= expected:
            raise AssertionError((actual, expected))

    @classmethod
    def seed_boundary(cls, image, metadata):
        if metadata.inodes_per_group < 16:
            raise AssertionError("fixture needs at least sixteen inodes per 4 KiB inode-table block")
        # Keep the huge unwritten filler in inode table 1 rather than the root
        # table or boundary table. Root-directory transactions need not walk
        # its complete mapping while validating a related inode-table image.
        commands = [f"write /dev/null /seed-{index:04d}" for index in range(5)]
        commands.append("write /dev/null /filler")  # inode 17, separate from root inode 2.
        commands.extend(f"write /dev/null /seed-{index:04d}" for index in range(5, 20))
        commands.append("write /dev/null /boundary")  # inode 33, separate from the filler.
        remaining = 128 * metadata.inodes_per_group - 33
        commands.extend(f"write /dev/null /seed-{index:04d}" for index in range(20, 20 + remaining))
        cls.debug(image, commands)
        for name, expected in (("filler", 17), ("boundary", 33)):
            value = run("debugfs", "-R", "stat /" + name, image).stdout
            match = re.search(rb"Inode:\s*(\d+)", value)
            if match is None or int(match[1]) != expected:
                raise AssertionError((name, expected, value))

        def is_power(number, base):
            if not number:
                return False
            while number % base == 0:
                number //= base
            return number == 1

        protected = set()
        table_blocks = (metadata.inodes_per_group * metadata.inode_bytes + metadata.block_bytes - 1) // \
                       metadata.block_bytes
        gdt_blocks = (metadata.groups * metadata.descriptor_bytes + metadata.block_bytes - 1) // metadata.block_bytes
        for group in range(metadata.groups):
            value = metadata.group(group)
            protected.update((value["block_bitmap"], value["inode_bitmap"]))
            protected.update(range(value["inode_table"], value["inode_table"] + table_blocks))
            if group in (0, 1) or any(is_power(group, base) for base in (3, 5, 7)):
                first = metadata.first_data + group * metadata.blocks_per_group
                protected.update(range(first, first + 1 + gdt_blocks))

        def first_free(group):
            value = metadata.group(group)
            bitmap = pread_exact(metadata.descriptor, metadata.block_bytes,
                                  value["block_bitmap"] * metadata.block_bytes)
            for bit in range(metadata.blocks_per_group):
                physical = metadata.first_data + group * metadata.blocks_per_group + bit
                if physical >= metadata.blocks:
                    break
                if physical in protected or (not value["flags"] & 2 and bitmap[bit // 8] & (1 << (bit % 8))):
                    continue
                return physical
            raise AssertionError("no free fixture block in group " + str(group))

        points = [first_free(group) for group in range(120, 140)]
        commands = []
        for index, physical in enumerate(points):
            commands.extend((f"bmap /boundary {index * 2} {physical}", f"setb {physical}"))
        first = first_free(0)
        commands.extend((f"bmap /filler 0 {first}", f"setb {first}",
                         "set_inode_field /filler size 4096", "set_inode_field /filler blocks 8",
                         "set_inode_field /boundary size 159744", "set_inode_field /boundary blocks 160"))
        cls.debug(image, commands)
        with image.open("r+b") as stream:
            for index, physical in enumerate(points):
                stream.seek(physical * metadata.block_bytes)
                stream.write(bytes([0x30 + index]) * metadata.block_bytes)
        # Public debugfs bmap/setb intentionally bypass aggregate counters and
        # lazy bitmap flags. Linux repairs this test fixture before native I/O.
        cls.check(image, repair=True)
        with Ext4Metadata(image) as current:
            to_allocate = sum(current.group(group)["free_blocks"] for group in range(128))
        cls.debug(image, [f"fallocate /filler 1 {to_allocate}"])
        cls.check(image)
        with Ext4Metadata(image) as current:
            remaining = [(group, current.group(group)["free_blocks"], current.group(group)["free_inodes"])
                         for group in range(128)
                         if current.group(group)["free_blocks"] or current.group(group)["free_inodes"]]
            if remaining:
                raise AssertionError("fixture failed to exhaust low groups: " + repr(remaining[:10]))
            if not current.group(128)["free_blocks"] or not current.group(128)["free_inodes"]:
                raise AssertionError("fixture has no high-group allocation space")

    def invoke(self, mode, image, output, cross=False, timeout=240):
        before = sparse_fingerprint(image, PHYSICAL_BUDGET)
        result = run(self.harness, mode, image, output, "cross" if cross else "plain",
                     env=self.environment, timeout=timeout)
        after = sparse_fingerprint(image, PHYSICAL_BUDGET)
        # Linux SEEK_DATA may classify an unwritten zero extent differently
        # after the native reader populated its page cache. Compare canonical
        # bytes plus write timestamps, never that representation-dependent map.
        for field in ("logical_bytes", "nonzero_page_fingerprint", "mtime_ns", "ctime_ns"):
            self.assertEqual(after[field], before[field], field)
        print(result.stdout.decode().strip(), flush=True)
        return result

    def materialize(self, image, delta):
        output = delta.with_suffix(".img")
        apply_overlay(image, output, delta, PHYSICAL_BUDGET)
        self.assertLessEqual(output.stat().st_blocks * 512, PHYSICAL_BUDGET)
        return output

    def test_32gib_high_group_allocation_inode_and_cross_group_truncate(self):
        delta = self.work / "normal.delta"
        self.invoke("normal", self.cross, delta, cross=True)
        image = self.materialize(self.cross, delta)
        self.check(image)
        expected = bytes((index * 73 + 11) % 256 for index in range(8209))
        self.assertEqual(run("debugfs", "-R", "cat /large-persisted", image).stdout, expected)
        self.assertEqual(run("debugfs", "-R", "cat /boundary", image).stdout, b"0" * 777)
        attribute = self.work / "large.attribute"
        run("debugfs", "-R", f"ea_get -f {attribute} /large-persisted user.large-volume", image)
        self.assertEqual(attribute.read_bytes(), b"S" * 600)

    def test_workspace_capacity_alignment_overlap_and_planning_refuse_before_write(self):
        self.assertIn(b"zero rejected writes", self.invoke("admission", self.cross, self.work).stdout)

    def test_high_group_metadata_alias_rejected_before_write(self):
        image = self.fixture("alias-17GiB", 17 * GIB, checksums=False)
        self.assertIn(b"alias rejected before target writes", self.invoke("alias", image, self.work).stdout)

    def test_1tib_sparse_linux_geometry_and_small_native_mutations(self):
        source = self.fixture("scale-1TiB", 1024 * GIB)
        delta = self.work / "one-tib.delta"
        self.invoke("normal", source, delta, timeout=240)
        image = self.materialize(source, delta)
        self.check(image)
        with Ext4Metadata(image) as metadata:
            self.assertEqual(metadata.groups, 8192)
        self.assertEqual(run("debugfs", "-R", "cat /large-persisted", image).stdout,
                         bytes((index * 73 + 11) % 256 for index in range(8209)))

    def test_large_cross_group_orphan_io_prefixes_and_linux_replay(self):
        output = self.work / "cuts"
        output.mkdir()
        message = self.invoke("cuts", self.cross, output, cross=True, timeout=360).stdout
        self.assertIn(b"large cross-group durable cuts passed", message)
        snapshots = sorted(output.glob("orphan-*.delta"))
        self.assertEqual(len(snapshots), 4)
        for delta in snapshots:
            with self.subTest(model=delta.stem):
                image = self.materialize(self.cross, delta)
                self.check(image, repair=True)
                self.assertEqual(run("debugfs", "-R", "cat /boundary", image).stdout, b"")
        final = self.materialize(self.cross, output / "native-recovered.delta")
        self.check(final)

    def test_held_orphan_inode_beyond_previous_bitset_and_reboot_recovery(self):
        source = self.work / "high-inode-1TiB.img"
        with source.open("xb") as stream:
            stream.truncate(1024 * GIB)
        # Lazy inode tables keep the 8,388,608-inode fixture physically small.
        # Fresh sparse-file holes already read as zero; only the selected
        # inode's table page is populated through the independent Linux tool.
        run("mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-I", "256", "-N", "8388608",
            "-J", "size=4", "-O", "^orphan_file,^resize_inode",
            "-E", "lazy_itable_init=1,lazy_journal_init=0", source)
        self.debug(source, ["write /dev/null /seed", "copy_inode /seed <4194305>", "seti <4194305>",
                            "set_inode_field <4194305> links_count 1", "link <4194305> /high-orphan",
                            "set_bg 4096 flags 4"])
        # debugfs direct inode/bitmap manipulation deliberately leaves group
        # summaries/checksums for Linux to repair before native use.
        self.check(source, repair=True)
        proof = sparse_fingerprint(source, PHYSICAL_BUDGET)
        self.assertLess(proof["allocated_bytes"], PHYSICAL_BUDGET)
        value = run("debugfs", "-R", "stat /high-orphan", source).stdout
        self.assertRegex(value, rb"Inode:\s*4194305\b")
        with Ext4Metadata(source) as metadata:
            self.assertEqual(metadata.groups * metadata.inodes_per_group, 8388608)
            self.assertEqual((4194305 - 1) // metadata.inodes_per_group, 4096)
        output = self.work / "high-inode"
        output.mkdir()
        result = self.invoke("high-held", source, output, timeout=240)
        self.assertIn(b"inode 4194305 held unlink/write", result.stdout)
        for delta in sorted(output.glob("*.delta")):
            with self.subTest(state=delta.stem):
                image = self.materialize(source, delta)
                self.check(image, repair=delta.stem == "high-held")
                self.assertNotIn(b"Inode:", run("debugfs", "-R", "stat /high-orphan", image).stdout)


if __name__ == "__main__":
    unittest.main()
