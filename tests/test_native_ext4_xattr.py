# SPDX-License-Identifier: Apache-2.0
"""Independent Linux xattr fixtures and every durable I/O cut for native transactions."""
import errno
import os
from pathlib import Path
import re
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


def crc32c(seed, data):
    for value in data:
        seed ^= value
        for _ in range(8):
            seed = (seed >> 1) ^ (0x82F63B78 if seed & 1 else 0)
    return seed


class NativeExt4XattrTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for program in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(program):
                raise unittest.SkipTest(program + " is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-ext4-xattr-")
        cls.work = Path(cls.temporary.name)
        cls.binary = cls.work / "xattr"
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            *(CORE / (name + ".cpp") for name in ("native", "journal", "write", "directory_index", "directory_hash", "mapping", "namespace", "xattr", "orphan")),
            ROOT / "tests/native_ext4_xattr_harness.cpp", "-Wl,--wrap=calloc", "-o", cls.binary)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:quarantine_size_mb=32",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.files = cls.work / "files"
        cls.files.mkdir()
        (cls.files / "source").write_bytes(b"original source bytes")
        (cls.files / "other").write_bytes(b"independent peer bytes")
        cls.value = cls.work / "binary-value"
        cls.value.write_bytes(bytes((i * 73) & 255 for i in range(600)))

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def fixture(self, block, attributes=False, shared=False, inode_size=256, extra_features=""):
        image = self.work / f"fixture-{block}-{attributes}-{shared}-{inode_size}-{extra_features}.img"
        if image.exists():
            return image
        with image.open("wb") as stream:
            stream.truncate(16 * 1024 * 1024)
        run("mke2fs", "-q", "-F", "-t", "ext4", "-b", block, "-I", inode_size,
            "-O", "^orphan_file" + extra_features, "-E", "lazy_itable_init=0,lazy_journal_init=0",
            "-d", self.files, image)
        if attributes:
            run("debugfs", "-w", "-R", 'ea_set /source user.linux "Linux generated body"', image)
            run("debugfs", "-w", "-R", f"ea_set -f {self.value} /source user.big", image)
        if shared:
            data = bytearray(image.read_bytes())
            source = self.inode_offset(image, data, "source")
            other = self.inode_offset(image, data, "other")
            physical = struct.unpack_from("<I", data, source + 0x68)[0]
            self.assertTrue(physical)
            struct.pack_into("<I", data, other + 0x68, physical)
            sectors = struct.unpack_from("<I", data, other + 0x1C)[0]
            struct.pack_into("<I", data, other + 0x1C, sectors + block // 512)
            self.reseal_inode(image, data, "other")
            struct.pack_into("<I", data, physical * block + 4, 2)
            self.reseal_block(data, physical)
            image.write_bytes(data)
        run("e2fsck", "-fn", image)
        return image

    def number(self, image, name):
        return int(re.search(rb"Inode: (\d+)", run("debugfs", "-R", f"stat /{name}", image).stdout)[1])

    def inode_offset(self, image, data, name):
        number = self.number(image, name)
        block = 1024 << struct.unpack_from("<I", data, 1024 + 0x18)[0]
        per_group = struct.unpack_from("<I", data, 1024 + 0x28)[0]
        size = struct.unpack_from("<H", data, 1024 + 0x58)[0]
        descriptor_size = max(32, struct.unpack_from("<H", data, 1024 + 0xFE)[0])
        descriptor = (2 if block == 1024 else 1) * block + ((number - 1) // per_group) * descriptor_size
        table = struct.unpack_from("<I", data, descriptor + 8)[0]
        return table * block + ((number - 1) % per_group) * size

    def seed(self, data):
        incompat = struct.unpack_from("<I", data, 1024 + 0x60)[0]
        return (struct.unpack_from("<I", data, 1024 + 0x270)[0] if incompat & 0x2000 else
                crc32c(0xFFFFFFFF, data[1024 + 0x68:1024 + 0x78]))

    def reseal_inode(self, image, data, name):
        if not struct.unpack_from("<I", data, 1024 + 0x64)[0] & 0x400:
            return
        number = self.number(image, name)
        offset = self.inode_offset(image, data, name)
        size = struct.unpack_from("<H", data, 1024 + 0x58)[0]
        raw = bytearray(data[offset:offset + size])
        extra = struct.unpack_from("<H", raw, 0x80)[0] if size > 128 else 0
        raw[0x7C:0x7E] = b"\0\0"
        if extra >= 4:
            raw[0x82:0x84] = b"\0\0"
        checksum = crc32c(self.seed(data), struct.pack("<I", number))
        checksum = crc32c(checksum, raw[0x64:0x68])
        checksum = crc32c(checksum, raw)
        struct.pack_into("<H", data, offset + 0x7C, checksum & 0xFFFF)
        if extra >= 4:
            struct.pack_into("<H", data, offset + 0x82, checksum >> 16)

    def reseal_block(self, data, physical):
        block = 1024 << struct.unpack_from("<I", data, 1024 + 0x18)[0]
        offset = physical * block
        struct.pack_into("<I", data, offset + 16, 0)
        if struct.unpack_from("<I", data, 1024 + 0x64)[0] & 0x400:
            checksum = crc32c(crc32c(self.seed(data), struct.pack("<Q", physical)), data[offset:offset + block])
            struct.pack_into("<I", data, offset + 16, checksum)

    def invoke(self, image, scenario, mode="normal"):
        return run(self.binary, image, self.work / "result.img", scenario, mode, env=self.environment, timeout=240)

    def test_linux_body_external_binary_and_native_round_trip(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                self.invoke(self.fixture(block, attributes=True), 0, "exercise")
                output = self.work / "linux-value"
                run("debugfs", "-R", f"ea_get -f {output} /source user.linux", self.work / "result.img")
                self.assertEqual(output.read_bytes(), b"Linux generated body")

    def test_native_external_hash_checksum_and_shared_copy_on_write(self):
        for block in (1024, 2048, 4096):
            for scenario in (1, 2, 3, 4, 5, 6, 7):
                with self.subTest(block=block, scenario=scenario):
                    self.invoke(self.fixture(block, attributes=scenario != 1, shared=scenario >= 5), scenario)
                    if scenario in (1, 2, 5):
                        output = self.work / "linux-value"
                        run("debugfs", "-R", f"ea_get -f {output} /source user.big", self.work / "result.img")
                        self.assertEqual(output.read_bytes(), bytes((i * 73 + (29 if scenario in (2, 5) else 0)) & 255
                                                                    for i in range(600)))

    def test_standard_list_hides_unaddressable_raw_keys_but_preserves_values(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                self.invoke(self.fixture(block, attributes=True), 0, "presentation")

    def test_every_xattr_write_flush_cut_and_shared_block_recovery(self):
        for block in (1024, 2048, 4096):
            for scenario in range(8):
                with self.subTest(block=block, scenario=scenario):
                    source = self.fixture(block, attributes=scenario >= 2, shared=scenario >= 5)
                    result = self.invoke(source, scenario, "crash")
                    print(f"block={block} scenario={scenario}: " + result.stdout.decode().strip(), flush=True)

    def test_malformed_and_unsupported_external_attributes_issue_no_writes(self):
        original = self.fixture(1024, attributes=True)
        for corruption in ("crc", "offset", "hash", "refcount", "value_inode", "feature", "duplicate"):
            with self.subTest(corruption=corruption):
                data = bytearray(original.read_bytes())
                offset = self.inode_offset(original, data, "source")
                physical = struct.unpack_from("<I", data, offset + 0x68)[0]
                start = physical * 1024
                if corruption == "crc":
                    data[start + 16] ^= 1
                elif corruption == "offset":
                    struct.pack_into("<H", data, start + 34, 1)
                elif corruption == "hash":
                    data[start + 44] ^= 1
                elif corruption == "refcount":
                    struct.pack_into("<I", data, start + 4, 1025)
                elif corruption == "value_inode":
                    struct.pack_into("<I", data, start + 36, 42)
                elif corruption == "feature":
                    compatible = struct.unpack_from("<I", data, 1024 + 0x5C)[0]
                    struct.pack_into("<I", data, 1024 + 0x5C, compatible & ~8)
                    struct.pack_into("<I", data, 1024 + 0x3FC, crc32c(0xFFFFFFFF, data[1024:1024 + 0x3FC]))
                else:
                    body = offset + 128 + struct.unpack_from("<H", data, offset + 0x80)[0]
                    self.assertEqual(data[body + 4], 5)  # Linux's short name "linux".
                    data[body + 4] = 3
                    data[body + 20:body + 28] = b"big\0\0\0\0\0"
                    self.reseal_inode(original, data, "source")
                if corruption != "crc":
                    self.reseal_block(data, physical)
                malformed = self.work / "malformed.img"
                malformed.write_bytes(data)
                self.invoke(malformed, errno.EOPNOTSUPP if corruption == "value_inode" else errno.EUCLEAN, "bad")

    def test_torn_private_and_shared_checkpoints_without_recovery_allocation(self):
        for block in (1024, 2048, 4096):
            for scenario in (2, 5):
                for mode in ("torn", "oom"):
                    with self.subTest(block=block, scenario=scenario, mode=mode):
                        self.invoke(self.fixture(block, attributes=True, shared=scenario == 5), scenario, mode)

    def test_inode_128_and_without_metadata_checksums_and_ext_attr_feature(self):
        for inode_size, features in ((128, ""), (256, ",^metadata_csum,^64bit"), (256, ",^ext_attr")):
            with self.subTest(inode_size=inode_size, features=features):
                self.invoke(self.fixture(1024, inode_size=inode_size, extra_features=features), 1)

    def test_failed_and_closed_mutations_stop_before_device_access(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                self.invoke(self.fixture(block), 1, "latch")


if __name__ == "__main__":
    unittest.main()
