# SPDX-License-Identifier: Apache-2.0
"""Real FAT/ISO carrier parsing, relocated files and backward FAT fragmentation."""
import importlib.util
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class InstallerSourceMediaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ('clang++', 'mkfs.vfat', 'mcopy', 'mmd', 'xorriso'):
            if not shutil.which(tool):
                raise unittest.SkipTest(tool + ' required')
        temporary = tempfile.TemporaryDirectory(prefix='xj380-file-source-')
        cls.addClassCleanup(temporary.cleanup)
        cls.work = Path(temporary.name)
        spec = importlib.util.spec_from_file_location('file_source_index', ROOT / 'tools/make_installer_stream_index.py')
        cls.index = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.index)
        cls.crc = cls.index.CRC()
        cls.addClassCleanup(cls.crc.close)
        encoder = cls.index.encoder
        cls.tree = cls.work / 'tree'
        (cls.tree / 'installer/boot-files/EFI/XJ380').mkdir(parents=True)
        cls.payload = cls.tree / 'installer/system-payload.pak'
        cls.payload.write_bytes(encoder.encode([
            encoder.Entry(b'/', encoder.DIRECTORY),
            encoder.Entry(b'/data', encoder.REGULAR, bytes(range(251)) * 12037),
        ]))
        cls.boot = cls.tree / 'installer/boot-files'
        cls.loader = cls.boot / 'EFI/XJ380/BOOTX64.EFI'
        cls.kernel = cls.boot / 'EFI/XJ380/kernel.krl'
        cls.loader.write_bytes(b'MZ' + bytes(range(126)))
        cls.kernel.write_bytes(b'\x7fELF' + bytes(range(124)))
        metadata = cls.work / 'metadata'
        cls.catalog = cls.tree / 'installer/system-index.pak'
        cls.index.prepare(cls.payload, metadata, cls.crc)
        cls.index.files(metadata, cls.payload, cls.catalog, cls.crc, cls.boot)
        cls.fat = cls.work / 'fat.img'
        with cls.fat.open('wb') as stream:
            stream.truncate(64 << 20)
        cls.run_tool('mkfs.vfat', '-F', '32', cls.fat)
        cls.run_tool('mmd', '-i', cls.fat, '::installer', '::installer/boot-files',
                     '::installer/boot-files/EFI', '::installer/boot-files/EFI/XJ380')
        cls.run_tool('mcopy', '-s', '-i', cls.fat, cls.tree / 'installer', '::/')
        cls.iso = cls.work / 'source.iso'
        cls.run_tool('xorriso', '-as', 'mkisofs', '-quiet', '-R', '-J', '-iso-level', '3',
                     '-o', cls.iso, cls.tree)
        cls.binary = cls.work / 'read-source'
        cls.run_tool('clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                     '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-idirafter', ROOT / 'include',
                     ROOT / 'tests/installer_source_media_harness.cpp',
                     ROOT / 'OpenXJ380/kernel/installer/source_media.cpp',
                     ROOT / 'OpenXJ380/kernel/installer/stream_index.cpp',
                     ROOT / 'OpenXJ380/kernel/installer/package.cpp',
                     ROOT / 'OpenXJ380/driver/fs/iso9660/native.cpp',
                     ROOT / 'OpenXJ380/driver/fs/iso9660/rock_ridge.cpp', '-o', cls.binary)

    @staticmethod
    def run_tool(*args):
        result = subprocess.run(list(map(str, args)), capture_output=True, text=True,
                                env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1',
                                     'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'})
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        return result.stdout

    def check(self, image, *, offset=0, length=None, reject=False, iso=False):
        output = self.run_tool(self.binary, self.catalog, image, self.payload, self.loader, self.kernel,
                               offset, length or image.stat().st_size, 'reject' if reject else 'read',
                               'iso' if iso else 'fat')
        self.assertIn('rejected' if reject else 'passed', output)

    def clone(self, name):
        target = self.work / name
        shutil.copyfile(self.fat, target)
        self.addCleanup(target.unlink, missing_ok=True)
        return target

    def geometry(self, image):
        volume = self.index.FatVolume(image)
        directory, _ = volume.find(volume.root, 'installer', True)
        first, size = volume.find(directory, 'system-payload.pak', False)
        chain = list(volume.chain(first))
        physical = [volume.physical(cluster) for cluster in chain]
        cluster_bytes = volume.cluster_bytes
        with image.open('rb') as stream:
            bpb = stream.read(512)
        volume.stream.close()
        return chain, physical, cluster_bytes, struct.unpack_from('<H', bpb, 14)[0] * 512, \
            struct.unpack_from('<I', bpb, 36)[0] * 512

    def test_fat_copy_with_runtime_positions(self):
        self.check(self.fat)

    def test_iso_source_without_firmware_iso_support(self):
        self.check(self.iso, iso=True)

    def test_production_hybrid_boot_volume_and_outer_payload(self):
        product = self.work / 'product'
        product.mkdir()
        self.addCleanup(shutil.rmtree, product)
        gui = product / 'installer-root.pak'
        gui.write_bytes(self.index.encoder.encode_legacy([
            self.index.encoder.Entry(b'/config', self.index.encoder.DIRECTORY)]))
        linked_payload = product / 'linked-payload.pak'
        linked_payload.symlink_to(self.payload)
        stage = product / 'iso-root'
        result = subprocess.run(['sh', str(ROOT / 'tools/make_installer_iso.sh'), str(stage),
                                 str(self.loader), str(self.kernel), str(gui), str(linked_payload), str(self.boot)],
                                cwd=product, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        image = product / 'XJ380-installer.iso'
        with image.open('rb') as stream:
            stream.seek(512)
            header = stream.read(512)
            self.assertEqual(header[:8], b'EFI PART')
            table, count, entry_bytes = struct.unpack_from('<QII', header, 72)
            stream.seek(table * 512)
            entries = stream.read(count * entry_bytes)
        import uuid
        matches = [entry for at in range(0, len(entries), entry_bytes)
                   if (entry := entries[at:at + entry_bytes])[:16] ==
                   uuid.UUID('c12a7328-f81f-11d2-ba4b-00a0c93ec93b').bytes_le]
        self.assertEqual(len(matches), 1)
        first, last = struct.unpack_from('<QQ', matches[0], 32)
        self.assertEqual((stage / 'installer/system-index.pak').read_bytes(), self.catalog.read_bytes())
        staged_payload = stage / 'installer/system-payload.pak'
        self.assertFalse(staged_payload.is_symlink())
        self.assertEqual(staged_payload.read_bytes(), self.payload.read_bytes())
        missing = subprocess.run(['mtype', '-i', f'{image}@@{first * 512}',
                                  '::installer/system-payload.pak'], capture_output=True)
        self.assertNotEqual(missing.returncode, 0, 'large payload must not be duplicated inside the bootstrap FAT')
        self.check(image, offset=first * 512, length=(last - first + 1) * 512, iso=True)
        from installer_usb_media import make_fat32_usb
        copied = product / 'iso-mode-usb.img'
        make_fat32_usb(image, copied, 128)
        with copied.open('rb') as stream:
            stream.seek(1024 + 32)
            start, end = struct.unpack('<QQ', stream.read(16))
            stream.seek(start * 512)
            bpb = stream.read(512)
        volume_bytes = (end - start + 1) * 512
        self.assertEqual(volume_bytes, 126 << 20)
        self.assertLessEqual(struct.unpack_from('<I', bpb, 32)[0] * 512, volume_bytes)
        self.check(copied, offset=start * 512, length=volume_bytes)

    def test_partition_offset_and_tail_padding(self):
        image = self.work / 'partitioned.img'
        self.addCleanup(image.unlink, missing_ok=True)
        with image.open('wb') as stream, self.fat.open('rb') as source:
            stream.write(bytes(1 << 20))
            shutil.copyfileobj(source, stream)
            stream.truncate((66 << 20))
        self.check(image, offset=1 << 20, length=64 << 20)

    def test_backwards_fragmented_fat_chain(self):
        image = self.clone('fragmented.img')
        chain, physical, cluster_bytes, reserved, fat_bytes = self.geometry(image)
        reordered = [chain[0], *reversed(chain[1:])]
        self.assertGreater(len(chain), 100)
        with image.open('r+b') as stream:
            chunks = []
            for position in physical:
                stream.seek(position)
                chunks.append(stream.read(cluster_bytes))
            base = physical[0] - (chain[0] - 2) * cluster_bytes
            for i, cluster in enumerate(reordered):
                stream.seek(base + (cluster - 2) * cluster_bytes)
                stream.write(chunks[i])
                for copy in range(2):
                    stream.seek(reserved + copy * fat_bytes + cluster * 4)
                    stream.write(struct.pack('<I', reordered[i + 1] if i + 1 < len(chain) else 0x0fffffff))
        self.check(image)

    def test_cycle_and_mismatched_fat_mirrors_are_refused(self):
        for mirrored in (True, False):
            with self.subTest(mirrored=mirrored):
                image = self.clone('bad-fat-' + str(mirrored) + '.img')
                chain, _, _, reserved, fat_bytes = self.geometry(image)
                with image.open('r+b') as stream:
                    for copy in range(2 if mirrored else 1):
                        stream.seek(reserved + copy * fat_bytes + chain[0] * 4)
                        stream.write(struct.pack('<I', chain[0]))
                self.check(image, reject=True)

    def test_catalog_must_match_the_firmware_loaded_copy(self):
        image = self.clone('wrong-catalog.img')
        wrong = self.work / 'wrong-index'
        data = bytearray(self.catalog.read_bytes())
        data[128] ^= 1
        wrong.write_bytes(data)
        self.run_tool('mcopy', '-o', '-i', image, wrong, '::installer/system-index.pak')
        self.check(image, reject=True)

    def test_file_catalog_bounds_are_checked_beyond_crc(self):
        original = self.catalog.read_bytes()
        table = struct.unpack_from('<Q', original, 72)[0]
        mutations = ((table + 8, 3), (table + 24 + 8, 0), (table + 24, 1),
                     (table + 16, 0), (24, 1), (32, 2))
        for ordinal, (at, value) in enumerate(mutations):
            with self.subTest(at=at, value=value):
                data = bytearray(original)
                struct.pack_into('<Q', data, at, value)
                struct.pack_into('<I', data, 120, self.crc.digest(data[128:]))
                struct.pack_into('<I', data, 124, self.crc.digest(data[:124]))
                invalid = self.work / f'bad-index-{ordinal}'
                invalid.write_bytes(data)
                output = self.run_tool(self.binary, invalid, self.fat, self.payload, self.loader, self.kernel,
                                       0, self.fat.stat().st_size, 'reject-index', 'fat')
                self.assertIn('rejected', output)

    def test_crosslinked_carrier_files_are_refused(self):
        image = self.clone('crosslinked.img')
        volume = self.index.FatVolume(image)
        directory = volume.root
        for name in ('installer', 'boot-files', 'EFI', 'XJ380'):
            directory, _ = volume.find(directory, name, True)
        loader, _ = volume.find(directory, 'BOOTX64.EFI', False)
        locations = [volume.physical(cluster) for cluster in volume.chain(directory)]
        unit = volume.cluster_bytes
        volume.stream.close()
        changed = False
        with image.open('r+b') as stream:
            for position in locations:
                stream.seek(position)
                data = bytearray(stream.read(unit))
                for at in range(0, unit, 32):
                    if data[at:at + 11] != b'KERNEL  KRL':
                        continue
                    struct.pack_into('<H', data, at + 20, loader >> 16)
                    struct.pack_into('<H', data, at + 26, loader & 65535)
                    changed = True
                stream.seek(position)
                stream.write(data)
        self.assertTrue(changed)
        self.check(image, reject=True)

    def test_source_truncation_is_refused(self):
        image = self.clone('truncated.img')
        with image.open('r+b') as stream:
            stream.truncate(1024 * 1024)
        self.check(image, reject=True)


if __name__ == '__main__':
    unittest.main()
