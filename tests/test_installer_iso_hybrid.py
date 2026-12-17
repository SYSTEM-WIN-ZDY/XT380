#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build a real ISO and check its shared optical/USB volume and stream offsets."""
import hashlib
import importlib.util
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib


ROOT = Path(__file__).resolve().parents[1]
ESP_TYPE = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b").bytes_le


class InstallerIsoHybridTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("xorriso", "mkfs.vfat", "mmd", "mcopy"):
            if not shutil.which(tool):
                raise unittest.SkipTest(tool + " is required")
        if not (shutil.which("clang") or shutil.which("cc")):
            raise unittest.SkipTest("a host C compiler is required")
        temporary = tempfile.TemporaryDirectory(prefix="xj380-installer-iso-hybrid-")
        cls.addClassCleanup(temporary.cleanup)
        cls.work = Path(temporary.name)
        spec = importlib.util.spec_from_file_location("hybrid_pak_encoder", ROOT / "tools/make_pak.py")
        encoder = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = encoder
        spec.loader.exec_module(encoder)
        cls.efi = b"EFI fixture\n"
        cls.kernel = b"kernel fixture\n"
        cls.root = struct.pack("<8sQHHIQ", b"XJPAK10\0", 1, 1, 2, 0o755, 0) + b"/"
        payload = bytes(range(251)) * 523 + b"unaligned end"
        cls.system = encoder.encode([encoder.Entry(b"/", encoder.DIRECTORY, mode=0o755),
                                     encoder.Entry(b"/payload", encoder.REGULAR, payload)])
        inputs = []
        for name, data in (("BOOTX64.efi", cls.efi), ("kernel.krl", cls.kernel),
                           ("installer-root.pak", cls.root), ("system-payload.pak", cls.system)):
            path = cls.work / name
            path.write_bytes(data)
            inputs.append(path)
        cls.stage = cls.work / "iso-root"
        result = subprocess.run(["sh", str(ROOT / "tools/make_installer_iso.sh"), str(cls.stage),
                                 *map(str, inputs)], cwd=cls.work, capture_output=True, timeout=60)
        if result.returncode:
            raise AssertionError(result.stderr.decode(errors="replace"))
        cls.iso = cls.work / "XJ380-installer.iso"

    def read_at(self, offset, size):
        with self.iso.open("rb") as stream:
            stream.seek(offset)
            data = stream.read(size)
        self.assertEqual(len(data), size)
        return data

    def gpt(self, lba):
        header = self.read_at(lba * 512, 512)
        self.assertEqual(header[:8], b"EFI PART")
        header_bytes, stored_crc = struct.unpack_from("<II", header, 12)
        self.assertGreaterEqual(header_bytes, 92)
        self.assertLessEqual(header_bytes, 512)
        checked = bytearray(header[:header_bytes])
        checked[16:20] = bytes(4)
        self.assertEqual(zlib.crc32(checked), stored_crc)
        self.assertEqual(struct.unpack_from("<Q", header, 24)[0], lba)
        table_lba, count, entry_bytes, table_crc = struct.unpack_from("<QIII", header, 72)
        self.assertLessEqual(count, 4096)
        self.assertEqual(entry_bytes, 128)
        table = self.read_at(table_lba * 512, count * entry_bytes)
        self.assertEqual(zlib.crc32(table), table_crc)
        entries = [table[at:at + entry_bytes] for at in range(0, len(table), entry_bytes)
                   if table[at:at + 16] != bytes(16)]
        return header, entries

    def esp(self):
        _, entries = self.gpt(1)
        partitions = [entry for entry in entries if entry[:16] == ESP_TYPE]
        self.assertEqual(len(partitions), 1)
        start, end = struct.unpack_from("<QQ", partitions[0], 32)
        return start * 512, (end - start + 1) * 512

    def test_primary_and_backup_gpt_and_protective_mbr(self):
        sectors = self.iso.stat().st_size // 512
        mbr = self.read_at(0, 512)
        self.assertEqual(mbr[510:], b"\x55\xaa")
        self.assertEqual(mbr[450], 0xee)
        self.assertEqual(struct.unpack_from("<II", mbr, 454), (1, sectors - 1))
        primary, entries = self.gpt(1)
        backup, backup_entries = self.gpt(sectors - 1)
        self.assertEqual(struct.unpack_from("<Q", primary, 32)[0], sectors - 1)
        self.assertEqual(struct.unpack_from("<Q", backup, 32)[0], 1)
        self.assertEqual(primary[40:72], backup[40:72])
        self.assertEqual(entries, backup_entries)
        first, last = struct.unpack_from("<QQ", primary, 40)
        ranges = sorted(struct.unpack_from("<QQ", entry, 32) for entry in entries)
        for start, end in ranges:
            self.assertLessEqual(first, start)
            self.assertLessEqual(start, end)
            self.assertLessEqual(end, last)
        for left, right in zip(ranges, ranges[1:]):
            self.assertLess(left[1], right[0])

    def test_optical_catalog_and_usb_esp_share_the_unchanged_fat_image(self):
        catalog_lba = None
        for lba in range(16, 32):
            descriptor = self.read_at(lba * 2048, 2048)
            self.assertEqual(descriptor[1:6], b"CD001")
            if descriptor[0] == 0 and descriptor[7:39].rstrip(b"\0 ") == b"EL TORITO SPECIFICATION":
                catalog_lba = struct.unpack_from("<I", descriptor, 71)[0]
                break
        self.assertIsNotNone(catalog_lba)
        catalog = self.read_at(catalog_lba * 2048, 64)
        self.assertEqual(catalog[:2], b"\x01\xef")
        self.assertEqual(catalog[30:32], b"\x55\xaa")
        self.assertEqual(sum(struct.unpack("<16H", catalog[:32])) & 0xffff, 0)
        self.assertEqual(catalog[32:34], b"\x88\0")
        optical_start = struct.unpack_from("<I", catalog, 40)[0] * 2048
        start, size = self.esp()
        self.assertEqual(start, optical_start)
        image = self.stage / "EFI/BOOT/efiboot.img"
        self.assertEqual(size, image.stat().st_size)
        actual, expected = hashlib.sha256(), hashlib.sha256()
        with self.iso.open("rb") as iso, image.open("rb") as fat:
            iso.seek(start)
            for chunk in iter(lambda: fat.read(1 << 20), b""):
                actual.update(iso.read(len(chunk)))
                expected.update(chunk)
        self.assertEqual(actual.digest(), expected.digest())

    def volume_file(self, path):
        start, _ = self.esp()
        result = subprocess.run(["mcopy", "-i", f"{self.iso}@@{start}", "::/" + path, "-"],
                                capture_output=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        return result.stdout

    def test_usb_partition_contains_the_loader_kernel_and_packages(self):
        for name, expected in (("EFI/BOOT/BOOTX64.EFI", self.efi),
                               ("installer/installer-kernel.elf", self.kernel),
                               ("installer/installer-root.pak", self.root),
                               ("installer/system-payload.pak", self.system)):
            with self.subTest(path=name):
                self.assertEqual(self.volume_file(name), expected)

    def test_stream_extents_resolve_to_the_original_payload_on_both_boot_paths(self):
        index = self.volume_file("installer/system-index.pak")
        self.assertEqual(index[:8], b"XJSTRM01")
        index_bytes, data_bytes, count = struct.unpack_from("<QQQ", index, 16)
        table_offset = struct.unpack_from("<Q", index, 72)[0]
        self.assertEqual(index_bytes, len(index))
        self.assertEqual(data_bytes, len(self.system))
        self.assertGreater(count, 0)
        self.assertEqual(table_offset + count * 24, len(index))
        volume_start, volume_bytes = self.esp()
        data = bytearray()
        for at in range(table_offset, len(index), 24):
            logical, physical, size = struct.unpack_from("<QQQ", index, at)
            self.assertEqual(logical, len(data))
            self.assertLessEqual(physical + size, volume_bytes)
            data += self.read_at(volume_start + physical, size)
        self.assertEqual(data, self.system)


if __name__ == "__main__":
    unittest.main()
