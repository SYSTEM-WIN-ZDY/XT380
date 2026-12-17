#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Real FAT32 CLI image sizes, bounded BPBs and atomic malformed-output rejection."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

from test_disk_image import ROOT, gpt_partitions, images


class Fat32GeometryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for command in ("sgdisk", "mkfs.vfat", "fsck.fat", "mcopy"):
            if not shutil.which(command):
                raise unittest.SkipTest(f"{command} is needed for real FAT32 image tests")

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="xj380-fat32-geometry-")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.root = self.work / "staged root"
        self.files = {"EFI/BOOT/BOOTX64.EFI": b"MZ EFI fixture",
                      "system/kernel.krl": bytes(range(256)) * 17,
                      "system/activept.cfk": b"",
                      "config/README.md": b"configuration guide\n",
                      "apps/private/app.elf": b"\x7fELF application\xff\x80"}
        for name, data in self.files.items():
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)

    def extract(self, image, first, last):
        target = self.work / "partition.img"
        size = (last - first + 1) * 512
        with target.open("wb") as outgoing:
            outgoing.truncate(size)
            with image.open("rb") as incoming:
                incoming.seek(first * 512)
                remaining = size
                while remaining:
                    chunk = incoming.read(min(4 * images.MIB, remaining))
                    self.assertTrue(chunk)
                    if chunk.count(0) == len(chunk):
                        outgoing.seek(len(chunk), os.SEEK_CUR)
                    else:
                        outgoing.write(chunk)
                    remaining -= len(chunk)
        return target

    def test_public_cli_auto_and_explicit_sizes_linux_fsck_and_mcopy_roundtrip(self):
        for size, arguments in ((66, []), (512, ["--size-mib", "512"]), (3072, ["--size-mib", "3072"])):
            with self.subTest(size=size):
                image = self.work / f"fat32-{size}.img"
                result = subprocess.run([sys.executable, str(ROOT / "OpenXJ380/tools/make_disk_image.py"),
                                         "--root", str(self.root), "--image", str(image), "--fs", "fat32",
                                         "--sudo", "", *arguments], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual(image.stat().st_size, size * images.MIB)
                partitions = gpt_partitions(image)
                self.assertEqual(len(partitions), 1)
                kind, first, last, _ = partitions[0]
                self.assertEqual(kind, str(images.ESP_TYPE_GUID))
                self.assertEqual((last - first + 1) * 512, (size - 2) * images.MIB)
                device = f"{image}@@{first * 512}"
                for name in ("system/kernel.krl", "config/README.md", "apps/private/app.elf"):
                    target = self.work / "readback.bin"
                    subprocess.run(["mcopy", "-o", "-i", device, f"::/{name}", str(target)],
                                   check=True, capture_output=True)
                    self.assertEqual(target.read_bytes(), self.files[name])
                added = self.work / "host-roundtrip.txt"
                added.write_bytes(b"FAT32 partition roundtrip\n" + bytes(range(256)))
                subprocess.run(["mcopy", "-o", "-i", device, str(added), "::/roundtrip.txt"],
                               check=True, capture_output=True)
                recovered = self.work / "roundtrip-readback.txt"
                subprocess.run(["mcopy", "-o", "-i", device, "::/roundtrip.txt", str(recovered)],
                               check=True, capture_output=True)
                self.assertEqual(recovered.read_bytes(), added.read_bytes())
                self.assertEqual(gpt_partitions(image), partitions)  # Both GPT CRCs remain intact after writes.
                partition = self.extract(image, first, last)
                images.verify_fat32(partition)
                with partition.open("rb") as stream:
                    boot = stream.read(512)
                self.assertLessEqual(struct.unpack_from("<I", boot, 32)[0] * 512, partition.stat().st_size)
                check = subprocess.run(["fsck.fat", "-vn", str(partition)], capture_output=True, text=True)
                self.assertEqual(check.returncode, 0, check.stdout + check.stderr)
                self.assertEqual({name: (self.root / name).read_bytes() for name in self.files}, self.files)

    def test_smaller_filesystem_is_valid_but_malformed_bpb_is_rejected(self):
        partition = self.work / "partition.img"
        capacity = 510 * images.MIB
        images.create_file(partition, capacity)
        subprocess.run(["mkfs.vfat", "-F", "32", "-S", "512", str(partition)], check=True, capture_output=True)
        with partition.open("rb") as stream:
            original = stream.read(512)
        images.verify_fat32(partition)
        # A bounded filesystem may be substantially smaller than the partition,
        # independently of which host mkfs versions round a partial track.
        with partition.open("r+b") as stream:
            stream.truncate(capacity + 16 * images.MIB)
        images.verify_fat32(partition)
        reserved = struct.unpack_from("<H", original, 14)[0]
        fat_size = struct.unpack_from("<I", original, 36)[0]
        data_start = reserved + original[16] * fat_size
        clusters = (struct.unpack_from("<I", original, 32)[0] - data_start) // original[13]
        mutations = {
            "signature": (510, b"\0\0"), "sector size": (11, struct.pack("<H", 1024)),
            "zero cluster": (13, b"\0"), "nonpower cluster": (13, b"\3"),
            "oversized cluster": (13, b"\xff"), "reserved": (14, bytes(2)), "FAT count": (16, b"\0"),
            "FAT16 root entries": (17, struct.pack("<H", 512)),
            "FAT16 sector count": (19, struct.pack("<H", 100)),
            "FAT16 table size": (22, struct.pack("<H", 1)), "zero size": (32, bytes(4)),
            "past partition": (32, struct.pack("<I", capacity // 512 + 1)),
            "no data region": (32, struct.pack("<I", data_start)), "zero FAT": (36, bytes(4)),
            "FAT past volume": (36, struct.pack("<I", capacity // 512)),
            "insufficient FAT entries": (36, struct.pack("<I", 1)),
            "one missing FAT entry": (32, struct.pack("<II", reserved + original[16] * 512 +
                                                      (512 * 128 - 1) * original[13], 512)),
            "FAT16 cluster count": (32, struct.pack("<I", data_start + 65524 * original[13])),
            "root reserved 0": (44, bytes(4)), "root reserved 1": (44, struct.pack("<I", 1)),
            "root past data": (44, struct.pack("<I", clusters + 2)),
            "root high bits": (44, struct.pack("<I", 0xf0000002)),
            "new FAT version": (42, struct.pack("<H", 1)),
            "reserved flags": (40, struct.pack("<H", 0x10)),
            "active FAT index": (40, struct.pack("<H", 0x80 | original[16])),
            "FSInfo boot overlap": (48, bytes(2)), "FSInfo beyond reserved": (48, struct.pack("<H", reserved)),
            "backup beyond reserved": (50, struct.pack("<H", reserved)),
        }
        for name, (offset, data) in mutations.items():
            with self.subTest(name=name):
                boot = bytearray(original)
                boot[offset:offset + len(data)] = data
                with partition.open("r+b") as stream:
                    stream.truncate(capacity)
                    stream.seek(0)
                    stream.write(boot)
                with self.assertRaises(ValueError):
                    images.verify_fat32(partition)
        for size in (0, 511, capacity - 1):
            with self.subTest(size=size):
                with partition.open("r+b") as stream:
                    stream.truncate(size)
                    if size >= 512:
                        stream.seek(0)
                        stream.write(original)
                with self.assertRaises(ValueError):
                    images.verify_fat32(partition)

    def test_bad_actual_mkfs_bpb_preserves_previous_output(self):
        image = self.work / "previous.img"
        image.write_bytes(b"previous working image")
        execute = images.run

        def corrupt_geometry(arguments, sudo=None):
            execute(arguments, sudo)
            if arguments[0] == "mkfs.vfat":
                partition = Path(arguments[-1])
                with partition.open("r+b") as stream:
                    stream.seek(32)
                    stream.write(struct.pack("<I", partition.stat().st_size // 512 + 1))

        with mock.patch.object(images, "run", side_effect=corrupt_geometry), self.assertRaises(ValueError):
            images.build_image(self.root, image, filesystem="fat32", size_mib=512)
        self.assertEqual(image.read_bytes(), b"previous working image")
        self.assertEqual(list(self.work.glob(".previous.img-*")), [])
        self.assertEqual({name: (self.root / name).read_bytes() for name in self.files}, self.files)


if __name__ == "__main__":
    unittest.main()
