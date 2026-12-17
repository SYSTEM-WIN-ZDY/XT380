# SPDX-License-Identifier: Apache-2.0
"""Pure native GPT profile checked against independent wire parsing and sgdisk.

Only owned temporary sparse files are used. This is no installer activation,
device-lease, write ordering, flush or interrupted-installation test.
"""
import importlib.util
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest
import uuid
import zlib

ROOT = Path(__file__).resolve().parents[1]
MIB = 1 << 20
SECTOR = 512
TABLE = 16384


def run(*args, **kwargs):
    result = subprocess.run(list(map(str, args)), capture_output=True, **kwargs)
    if result.returncode:
        raise AssertionError((args, result.returncode, result.stdout, result.stderr))
    return result


class InstallerDiskLayoutTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not shutil.which("clang++"):
            raise unittest.SkipTest("clang++ required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-installer-layout-")
        cls.work = Path(cls.temporary.name)
        cls.binary = cls.work / "layout"
        cls.source = ROOT / "OpenXJ380/kernel/installer/disk_layout.cpp"
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-idirafter", ROOT / "OpenXJ380/include",
            cls.source, ROOT / "tests/installer_disk_layout_harness.cpp", "-o", cls.binary)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        spec = importlib.util.spec_from_file_location("installer_layout_host_image",
                                                     ROOT / "OpenXJ380/tools/make_disk_image.py")
        cls.images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.images)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def emit(self, size=512 * MIB, esp=64 * MIB):
        capture = self.work / "capture.bin"
        result = run(self.binary, "emit", capture, size, esp, env=self.environment)
        data = capture.read_bytes()
        self.assertEqual(len(data), 3 * SECTOR + TABLE)
        return [bytearray(data[0:512]), bytearray(data[512:1024]), bytearray(data[1536:]),
                bytearray(data[1024:1536]), bytearray(data[1536:])], list(map(int, result.stdout.split()))

    def image(self, blocks, size, name):
        path = self.work / (name + ".img")
        positions = (0, 1, 2, size // SECTOR - 1, size // SECTOR - 33)
        with path.open("wb") as stream:
            stream.truncate(size)
            for block, lba in zip(blocks, positions):
                stream.seek(lba * SECTOR)
                stream.write(block)
        return path

    def validate(self, blocks, expected, name, size=512 * MIB, esp=64 * MIB):
        path = self.image(blocks, size, name)
        result = run(self.binary, "validate", path, size, esp, int(expected), env=self.environment)
        self.assertIn(b"immutable=true", result.stdout)
        return path

    @staticmethod
    def repair_header(header):
        header[16:20] = bytes(4)
        struct.pack_into("<I", header, 16, zlib.crc32(header[:92]))

    def repair_tables(self, blocks):
        for header, table in ((blocks[1], blocks[2]), (blocks[3], blocks[4])):
            struct.pack_into("<I", header, 88, zlib.crc32(table))
            self.repair_header(header)

    def test_zero_io_preflight_and_buffer_contract(self):
        result = run(self.binary, "preflight", env=self.environment)
        self.assertIn(b"options=17 plans=10 spans=20 aliases=3", result.stdout)

    def test_geometry_wire_format_and_independent_sgdisk(self):
        profiles = ((98, 64), (99, 64), (512, 64), (3072, 64), (3072, 128), (8193, 256))
        for size_mib, esp_mib in profiles:
            with self.subTest(size_mib=size_mib, esp_mib=esp_mib):
                size = size_mib * MIB
                blocks, plan = self.emit(size, esp_mib * MIB)
                image = self.validate(blocks, True, f"valid-{size_mib}-{esp_mib}", size, esp_mib * MIB)
                layout = self.images.partition_layout("ext4", size_mib, esp_mib)
                total = size // SECTOR
                self.assertEqual(plan, [size, total, 2, total - 33, 34, total - 34,
                                        layout[0][1], layout[0][2], layout[1][1], layout[1][2]])
                self.assertEqual(blocks[2], blocks[4])
                self.assertEqual(blocks[0][:446], bytes(446))
                self.assertEqual(blocks[0][450], 0xEE)
                self.assertEqual(struct.unpack_from("<II", blocks[0], 454), (1, min(total - 1, 0xFFFFFFFF)))
                self.assertEqual(blocks[0][510:], b"\x55\xaa")
                for header, current, alternate, table_lba in ((blocks[1], 1, total - 1, 2),
                                                             (blocks[3], total - 1, 1, total - 33)):
                    checksum = struct.unpack_from("<I", header, 16)[0]
                    header_copy = header[:]
                    header_copy[16:20] = bytes(4)
                    self.assertEqual(checksum, zlib.crc32(header_copy[:92]))
                    self.assertEqual(header[:8], b"EFI PART")
                    self.assertEqual(struct.unpack_from("<II", header, 8), (0x10000, 92))
                    self.assertEqual(struct.unpack_from("<QQQQ", header, 24), (current, alternate, 34, total - 34))
                    self.assertEqual(header[56:72], bytes(range(1, 17)))
                    self.assertEqual(struct.unpack_from("<QIII", header, 72),
                                     (table_lba, 128, 128, zlib.crc32(blocks[2])))
                    self.assertEqual(header[92:], bytes(420))
                for index, (label, first, last, kind) in enumerate(layout):
                    entry = blocks[2][index * 128:(index + 1) * 128]
                    expected_type = self.images.ROOT_TYPE_GUID if kind == "8300" else self.images.ESP_TYPE_GUID
                    self.assertEqual(uuid.UUID(bytes_le=bytes(entry[:16])), expected_type)
                    self.assertEqual(entry[16:32], bytes(range(33 + 32 * index, 49 + 32 * index)))
                    self.assertEqual(struct.unpack_from("<QQQ", entry, 32), (first, last, 0))
                    self.assertEqual(entry[56:].decode("utf-16-le").rstrip("\0"), label)
                self.assertEqual(blocks[2][256:], bytes(TABLE - 256))
                if shutil.which("sgdisk"):
                    verified = run("sgdisk", "-v", image)
                    self.assertIn(b"No problems found", verified.stdout)

    def test_extreme_geometry_avoids_overflow_and_saturates_protective_mbr(self):
        for size in (1 << 41, 1 << 42, ((1 << 64) - 1) & -MIB):
            with self.subTest(size=size):
                blocks, plan = self.emit(size)
                self.assertEqual(plan[0], size)
                self.assertEqual(plan[1], size // SECTOR)
                self.assertEqual(struct.unpack_from("<I", blocks[0], 458)[0], min(size // SECTOR - 1, 0xFFFFFFFF))
                self.assertLess(plan[9], plan[5])
                self.assertEqual((plan[8] - plan[6]) * SECTOR, size - 66 * MIB)

    def test_header_corruption_and_repaired_crc_semantic_errors(self):
        # These mutations are accepted by a checksum-only verifier after repair.
        mutations = ((0, b"X"), (8, struct.pack("<I", 0x10001)), (12, struct.pack("<I", 91)),
                     (20, b"\x01"), (24, struct.pack("<Q", 2)), (32, struct.pack("<Q", 123)),
                     (40, struct.pack("<Q", 2048)), (48, struct.pack("<Q", 4096)), (56, b"\x99"),
                     (72, struct.pack("<Q", (1 << 64) - 1)), (80, struct.pack("<I", 127)),
                     (84, struct.pack("<I", 256)), (88, struct.pack("<I", 123)), (92, b"\x01"))
        for which in (1, 3):
            for index, (offset, payload) in enumerate(mutations):
                with self.subTest(header=which, offset=offset):
                    blocks, _ = self.emit()
                    blocks[which][offset:offset + len(payload)] = payload
                    self.repair_header(blocks[which])
                    self.validate(blocks, False, f"header-{which}-{index}")
        blocks, _ = self.emit()
        blocks[1][16] ^= 1
        self.validate(blocks, False, "bad-header-crc")

    def test_partition_semantics_reject_even_with_all_crcs_repaired(self):
        mutations = ((0, b"\x99"), (16, bytes(16)), (32, struct.pack("<Q", 1)),
                     (40, struct.pack("<Q", (1 << 64) - 1)), (48, struct.pack("<Q", 1)),
                     (56, b"Y"), (57, b"\x01"), (128, b"\x99"), (144, bytes(range(33, 49))),
                     (160, struct.pack("<Q", 2048)), (256, b"\x01"), (TABLE - 1, b"\x01"))
        for index, (offset, payload) in enumerate(mutations):
            with self.subTest(offset=offset):
                blocks, _ = self.emit()
                for table in (blocks[2], blocks[4]):
                    table[offset:offset + len(payload)] = payload
                self.repair_tables(blocks)
                self.validate(blocks, False, f"table-{index}")
        blocks, _ = self.emit()
        blocks[4][56] = ord("Y")
        self.repair_tables(blocks)
        self.validate(blocks, False, "different-tables-valid-crcs")
        blocks, _ = self.emit()
        blocks[2][56] = ord("Y")
        self.validate(blocks, False, "bad-array-crc")

    def test_protective_mbr_and_actual_device_geometry(self):
        for offset, value in ((0, 1), (446, 0x80), (448, 3), (450, 0xEF), (451, 0), (454, 2),
                               (458, 1), (462, 1), (510, 0), (511, 0)):
            with self.subTest(offset=offset):
                blocks, _ = self.emit()
                blocks[0][offset] = value
                self.validate(blocks, False, f"mbr-{offset}")
        # Load at actual physical-size-derived locations; never follow old GPT
        # offsets to find its backup. The primary is still wrong even if a
        # caller inadvertently duplicates the old backup at the new end.
        blocks, _ = self.emit()
        self.validate(blocks, False, "wrong-physical-size", 513 * MIB)

    def test_freestanding_object_has_no_runtime_imports_and_headers_mirror(self):
        obj = self.work / "disk_layout.o"
        run("clang++", "-std=c++17", "-O2", "-ffreestanding", "-fno-builtin", "-fno-exceptions",
            "-fno-rtti", "-I", ROOT / "OpenXJ380/include", "-c", self.source, "-o", obj)
        self.assertEqual(run("nm", "-u", obj).stdout, b"")
        header = ROOT / "include/installer/disk_layout.h"
        self.assertEqual(header.read_bytes(), (ROOT / "OpenXJ380/include/installer/disk_layout.h").read_bytes())
        self.assertTrue(header.read_text().startswith("#pragma once\n// SPDX-License-Identifier: Apache-2.0"))


if __name__ == "__main__":
    unittest.main()
