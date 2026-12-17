# SPDX-License-Identifier: Apache-2.0
"""Test production NTFS reads against disposable images from external host tools.

mkntfs/ntfscp are separate fixture-generating processes; no ntfs-3g code or
library is imported, translated or linked into the test or kernel.
"""
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

from ntfs_fixture import (CLUSTER, MFT, RECORD, REFERENCE, fixture, nonresident, record,
                          resident, standard, directory, attribute_list, restart_page,
                          with_restart_log, with_extension)


ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ntfs"


class NativeNtfsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("g++", "mkntfs", "ntfscp"):
            if not shutil.which(tool):
                raise unittest.SkipTest("missing external host tool: " + tool)
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-ntfs-")
        cls.work = Path(cls.temporary.name)
        cls.binary = cls.work / "reader"
        subprocess.run(["g++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(CORE),
                        str(CORE / "native.cpp"), str(CORE / "names.cpp"), str(ROOT / "tests/native_ntfs_harness.cpp"),
                        "-o", str(cls.binary)], check=True)
        cls.image = cls.work / "volume.img"
        with cls.image.open("wb") as stream:
            stream.truncate(32 * 1024 * 1024)
        subprocess.run(["mkntfs", "-F", "-Q", "-s", "512", "-c", "4096", str(cls.image)],
                       check=True, capture_output=True)
        cls.files = {"resident.txt": b"NTFS resident fixture\n",
                     "nonresident.bin": bytes((i * 79 + 17) % 256 for i in range(12000)),
                     "中文-🌟.txt": "只读 NTFS\n".encode(), "empty": b""}
        # Force external INDX nodes instead of testing only a resident root.
        cls.files.update({f"index-fixture-{i:03d}.txt": str(i).encode() for i in range(40)})
        for number, (name, data) in enumerate(cls.files.items()):
            source = cls.work / f"source-{number}"
            source.write_bytes(data)
            subprocess.run(["ntfscp", str(cls.image), str(source), "/" + name],
                           check=True, capture_output=True)
        cls.original = cls.image.read_bytes()

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def probe(self, operation="list", path="/", *arguments, image=None):
        return subprocess.run([str(self.binary), str(image or self.image), operation, path,
                               *map(str, arguments)], capture_output=True,
                              env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1",
                                   "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}, timeout=30)

    def test_list_and_resident_nonresident_unicode_reads_never_modify_image(self):
        before = hashlib.sha256(self.image.read_bytes()).digest()
        result = self.probe()
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        self.assertTrue(set(self.files).issubset(set(result.stdout.decode().splitlines())))
        for name, data in self.files.items():
            with self.subTest(name=name):
                result = self.probe("read", "/" + name)
                self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
                self.assertEqual(result.stdout, data)
        self.assertEqual(hashlib.sha256(self.image.read_bytes()).digest(), before)

    def test_random_ranges_eof_and_missing_names(self):
        for offset, length in ((0, 1), (511, 1025), (4090, 40), (11990, 100), (12000, 8), (2**64 - 1, 8)):
            result = self.probe("read", "/nonresident.bin", offset, length)
            self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
            self.assertEqual(result.stdout, self.files["nonresident.bin"][offset:offset + length])
        result = self.probe("read", "/absent")
        self.assertEqual(result.returncode, 2)
        self.assertIn(b"ERROR lookup -2", result.stderr)

    def test_large_external_directory_and_namespace_zero_follow_case_policy(self):
        image = self.work / "large-directory.img"
        with image.open("wb") as stream:
            stream.truncate(64 * 1024 * 1024)
        subprocess.run(["mkntfs", "-F", "-Q", "-s", "512", "-c", "4096", str(image)],
                       check=True, capture_output=True)
        source = self.work / "large-directory-source"
        source.write_bytes(b"large directory\n")
        expected = {f"entry-{number:05d}.txt" for number in range(4200)}
        for name in sorted(expected):
            subprocess.run(["ntfscp", str(image), str(source), "/" + name],
                           check=True, capture_output=True)
        before = hashlib.sha256(image.read_bytes()).digest()
        result = self.probe(image=image)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        names = result.stdout.decode().splitlines()
        self.assertTrue(expected.issubset(names))
        self.assertEqual(len(names), len(set(names)))
        # Windows also emits namespace zero. An ordinary directory uses UpCase
        # folding independently of this name field.
        result = self.probe("read", "/ENTRY-04199.TXT", image=image)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        self.assertEqual(result.stdout, source.read_bytes())
        result = self.probe("read", "/entry-04199.txt", image=image)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        self.assertEqual(result.stdout, source.read_bytes())
        self.assertEqual(hashlib.sha256(image.read_bytes()).digest(), before)

    def test_bad_geometry_truncated_device_and_torn_mft_fail(self):
        sector = struct.unpack_from("<H", self.original, 11)[0]
        cluster = sector * self.original[13]
        mft = struct.unpack_from("<Q", self.original, 48)[0] * cluster
        cases = []
        bad = bytearray(self.original)
        struct.pack_into("<Q", bad, 40, 2**64 - 1)
        cases.append(bad)
        cases.append(self.original[:4096])
        bad = bytearray(self.original)
        bad[mft + 510] ^= 1
        cases.append(bad)
        bad = bytearray(self.original)
        bad[13] = 3
        cases.append(bad)
        for number, data in enumerate(cases):
            image = self.work / f"bad-{number}.img"
            image.write_bytes(data)
            result = self.probe(image=image)
            self.assertEqual(result.returncode, 2, result.stderr.decode(errors="replace"))
            self.assertIn(b"ERROR mount", result.stderr)
            self.assertEqual(image.read_bytes(), data)

    def synthetic(self, data, operation="list", path="/", *arguments):
        image = self.work / "synthetic.img"
        image.write_bytes(data)
        result = self.probe(operation, path, *arguments, image=image)
        self.assertEqual(image.read_bytes(), data)
        return result

    def test_fragmented_runs_valid_data_length_sparse_holes_and_nested_directory(self):
        data = fixture()
        for name, expected in {
            "/hello.txt": b"hello\n",
            "/nested/inside.txt": b"nested\n",
            "/fragmented.bin": b"A" * CLUSTER + b"B" * (6000 - CLUSTER) + bytes(8192 - 6000),
            "/hole.bin": b"C" * CLUSTER + bytes(CLUSTER),
        }.items():
            with self.subTest(path=name):
                result = self.synthetic(data, "read", name)
                self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
                self.assertEqual(result.stdout, expected)

    def test_dirty_hibernating_and_initialized_log_volumes_are_rejected(self):
        for options, error in (({"dirty": True}, -117), ({"hibernation": True}, -95),
                               ({"initialized_log": True}, -5)):
            with self.subTest(options=options):
                result = self.synthetic(fixture(**options))
                self.assertEqual(result.returncode, 2, result.stderr.decode(errors="replace"))
                self.assertIn(f"ERROR mount {error}".encode(), result.stderr)

    def test_stale_record_references_and_bad_mapping_pairs_are_not_eof(self):
        data = fixture()
        # MFT header sequence differs from the directory's file reference.
        struct.pack_into("<H", data, MFT + 24 * RECORD + 16, 2)
        result = self.synthetic(data, "read", "/hello.txt")
        self.assertEqual(result.returncode, 2)
        self.assertIn(b"ERROR lookup -5", result.stderr)
        # A validly sized mapping outside the volume must be an I/O error.
        data = fixture()
        mapping = MFT + 25 * RECORD + 56 + 72 + 64
        data[mapping:mapping + 8] = b"\x21\x01\x80\x00\x11\x01\xfe\x00"
        result = self.synthetic(data, "read", "/fragmented.bin")
        self.assertEqual(result.returncode, 2)
        self.assertIn(b"ERROR operation -5", result.stderr)

    def test_malformed_attribute_lists_and_compression_are_rejected(self):
        data = fixture()
        # Change an otherwise valid resident DATA attribute into ATTRIBUTE_LIST.
        struct.pack_into("<I", data, MFT + 24 * RECORD + 56 + 72, 0x20)
        result = self.synthetic(data, "read", "/hello.txt")
        self.assertEqual(result.returncode, 2)
        self.assertIn(b"ERROR lookup -5", result.stderr)
        data = fixture()
        struct.pack_into("<H", data, MFT + 24 * RECORD + 56 + 72 + 12, 1)
        result = self.synthetic(data, "read", "/hello.txt")
        self.assertEqual(result.returncode, 2)
        self.assertIn(b"ERROR operation -95", result.stderr)

    def test_fragmented_mft_stream_reaches_records_in_a_second_extent(self):
        data = fixture()
        second = bytes(data[MFT + 4 * CLUSTER:MFT + 8 * CLUSTER])
        data[40 * CLUSTER:44 * CLUSTER] = second
        data[MFT + 4 * CLUSTER:MFT + 8 * CLUSTER] = bytes(4 * CLUSTER)
        data[MFT:MFT + RECORD] = record(0, [nonresident(b"\x11\x04\x04\x11\x04\x24\0", 8 * CLUSTER)])
        result = self.synthetic(data, "read", "/nested/inside.txt")
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        self.assertEqual(result.stdout, b"nested\n")

    def test_4096_byte_logical_sectors_keep_the_512_byte_usa_stride(self):
        image = self.work / "sector4096.img"
        with image.open("wb") as stream:
            stream.truncate(32 * 1024 * 1024)
        subprocess.run(["mkntfs", "-F", "-Q", "-s", "4096", "-c", "4096", str(image)],
                       check=True, capture_output=True)
        source = self.work / "sector4096.txt"
        source.write_bytes(b"fixed USA stride\n")
        subprocess.run(["ntfscp", str(image), str(source), "/sector.txt"], check=True, capture_output=True)
        before = hashlib.sha256(image.read_bytes()).digest()
        result = self.probe("read", "/sector.txt", image=image)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        self.assertEqual(result.stdout, source.read_bytes())
        self.assertEqual(hashlib.sha256(image.read_bytes()).digest(), before)

    def test_clean_initialized_lfs_11_and_20_logs_mount_without_replay(self):
        for major in (1, 2):
            data = with_restart_log(fixture(), restart_page(major=major), restart_page(major=major, revision=2))
            result = self.synthetic(data, 'read', '/HELLO.TXT')
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertEqual(result.stdout, b'hello\n')

    def test_restart_selection_never_uses_a_stale_clean_copy(self):
        for first, second, expected in (
            (restart_page(clean=True), restart_page(clean=False, lsn=0x890), -117),
            (restart_page(clean=False), restart_page(clean=True, lsn=0x890), 0),
            (restart_page(clean=True), restart_page(clean=False, revision=2), -117),
            (restart_page(clean=False), restart_page(clean=True, revision=2), 0),
        ):
            result = self.synthetic(with_restart_log(fixture(), first, second))
            self.assertEqual(result.returncode, 0 if expected == 0 else 2, result.stderr.decode())
            if expected:
                self.assertIn(f'ERROR mount {expected}'.encode(), result.stderr)

    def test_restart_corruption_and_unknown_version_are_rejected(self):
        for kind in ('usa', 'area', 'client-cycle', 'geometry', 'version'):
            page = restart_page()
            if kind == 'usa':
                page[510] ^= 1
            elif kind == 'area':
                struct.pack_into('<H', page, 24, 4090)
            elif kind == 'client-cycle':
                struct.pack_into('<H', page, 112+18, 0)
            elif kind == 'geometry':
                struct.pack_into('<I', page, 20, 3)
            else:
                struct.pack_into('<H', page, 28, 99)
            result = self.synthetic(with_restart_log(fixture(), second=page))
            self.assertEqual(result.returncode, 2, (kind, result.stderr.decode()))

    def test_resident_nonresident_attribute_lists_and_mft_bootstrap(self):
        expected = b'A'*CLUSTER + b'B'*(6000-CLUSTER) + bytes(8192-6000)
        for nonresident_list in (False, True):
            result = self.synthetic(with_extension(fixture(), nonresident_list=nonresident_list),
                                    'read', '/FRAGMENTED.BIN')
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertEqual(result.stdout, expected)
        result = self.synthetic(with_extension(fixture(), mft=True), 'read', '/nested/inside.txt')
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(result.stdout, b'nested\n')

    def test_oversized_sparse_mft_bootstrap_mapping_fails_without_wrapping_reads(self):
        data = fixture()
        value = attribute_list([(0x80, 2, 0, 0, ''), (0x80, 2, 0, 4, '')])
        # A stale reference back to MFT record zero forces a bootstrap read at
        # offset zero. An unchecked (2^52 * 4096) run length would wrap to zero.
        struct.pack_into('<Q', value, 32+16, 2 << 48)
        mapping = b'\x07' + (2**52).to_bytes(7, 'little') + b'\0'
        data[MFT:MFT+RECORD] = record(0, [resident(0x20, value, instance=3),
            nonresident(mapping, 8*CLUSTER, sparse=True, allocated=0, highest=2**52-1)])
        result = self.synthetic(data)
        self.assertEqual(result.returncode, 2, result.stderr.decode())
        self.assertIn(b'ERROR mount -5', result.stderr)

    def test_attribute_extension_owner_sequence_and_vcn_must_match(self):
        for kind in ('owner', 'sequence', 'gap', 'overlap', 'instance'):
            data = with_extension(fixture())
            base = MFT + 17*RECORD
            if kind == 'owner':
                struct.pack_into('<Q', data, base+32, REFERENCE | 24)
            elif kind == 'sequence':
                struct.pack_into('<H', data, base+16, 2)
            elif kind == 'instance':
                struct.pack_into('<H', data, base+56+14, 9)
            else:
                struct.pack_into('<Q', data, base+56+16, 2 if kind == 'gap' else 0)
            result = self.synthetic(data, 'read', '/fragmented.bin')
            self.assertEqual(result.returncode, 2, (kind, result.stderr.decode()))
            self.assertIn(b' -5', result.stderr)

    def test_named_index_standard_information_and_upcase_extensions(self):
        data = fixture()
        entries = [('hello.txt', 24, False, 6)]
        root_list = attribute_list([(0x10, 1, 5, 0, ''), (0x90, 9, 17, 0, '$I30')])
        data[MFT+5*RECORD:MFT+6*RECORD] = record(5, [standard(), resident(0x20, root_list)], directory=True)
        data[MFT+17*RECORD:MFT+18*RECORD] = record(17, [directory(5, entries)],
                                                                 owner=REFERENCE|5, directory=True)
        file_list = attribute_list([(0x10, 1, 18, 0, ''), (0x80, 8, 24, 0, '')])
        data[MFT+24*RECORD:MFT+25*RECORD] = record(24, [resident(0x20, file_list), resident(0x80, b'hello\n')])
        data[MFT+18*RECORD:MFT+19*RECORD] = record(18, [standard()], owner=REFERENCE|24)
        table_list = attribute_list([(0x10, 1, 10, 0, ''), (0x80, 2, 10, 0, ''),
                                     (0x80, 2, 19, 16, '')])
        data[MFT+10*RECORD:MFT+11*RECORD] = record(10, [standard(), resident(0x20, table_list, instance=3),
            nonresident(b'\x11\x10\x40\0', 32*CLUSTER, highest=15)])
        data[MFT+19*RECORD:MFT+20*RECORD] = record(19, [
            nonresident(b'\x11\x10\x50\0', 0, lowest=16, highest=31)], owner=REFERENCE|10)
        result = self.synthetic(data, 'read', '/HELLO.TXT')
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(result.stdout, b'hello\n')

    def test_unicode_upcase_and_per_directory_sensitive_flag(self):
        for sensitive in (False, True):
            data = fixture()
            entries = [('Öl.txt', 24, False, 6), ('hello.txt', 25, False, 8192)]
            data[MFT+5*RECORD:MFT+6*RECORD] = record(5, [standard(case_sensitive=sensitive), directory(5, entries)], directory=True)
            result = self.synthetic(data, 'read', '/öl.TXT')
            self.assertEqual(result.returncode, 2 if sensitive else 0, result.stderr.decode())
            if not sensitive:
                self.assertEqual(result.stdout, b'hello\n')
            result = self.synthetic(data, 'read', '/Öl.txt')
            self.assertEqual(result.returncode, 0, result.stderr.decode())

    def test_persistent_volume_policy_flags_are_not_dirty_flags(self):
        data = fixture()
        value = bytearray(12)
        value[8:10] = b'\x03\x01'
        struct.pack_into('<H', value, 10, 0x3c80)
        data[MFT+3*RECORD:MFT+4*RECORD] = record(3, [standard(), resident(0x70, value)])
        result = self.synthetic(data, 'read', '/hello.txt')
        self.assertEqual(result.returncode, 0, result.stderr.decode())

    def test_inactive_hibernation_header_is_allowed_but_active_is_refused(self):
        data = fixture(hibernation=True)
        data[MFT+24*RECORD:MFT+25*RECORD] = record(24, [standard(), resident(0x80, bytes(128))])
        self.assertEqual(self.synthetic(data).returncode, 0)
        data[MFT+24*RECORD:MFT+25*RECORD] = record(24, [standard(), resident(0x80, b'hibr'+bytes(124))])
        result = self.synthetic(data)
        self.assertEqual(result.returncode, 2)
        self.assertIn(b'ERROR mount -95', result.stderr)

    def test_ambiguous_hibernation_names_and_invalid_upcase_are_rejected(self):
        data = fixture()
        data[MFT+5*RECORD:MFT+6*RECORD] = record(5, [standard(), directory(5, [
            ('hiberfil.sys', 24, False, 6), ('HIBERFIL.SYS', 28, False, 7)])], directory=True)
        result = self.synthetic(data)
        self.assertEqual(result.returncode, 2)
        self.assertIn(b'ERROR mount -5', result.stderr)
        data = fixture()
        struct.pack_into('<H', data, 64*CLUSTER + ord('a')*2, ord('a'))
        result = self.synthetic(data)
        self.assertEqual(result.returncode, 2)
        self.assertIn(b'ERROR mount -5', result.stderr)

    def test_dos_aliases_are_deduplicated_and_case_collisions_are_not_guessed(self):
        from ntfs_fixture import p2_volume
        data = p2_volume()
        result = self.synthetic(data)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        names = result.stdout.decode().splitlines()
        self.assertIn('resident.txt', names)
        self.assertNotIn('RESIDE~1.TXT', names)
        result = self.synthetic(data, 'read', '/RESIDE~1.TXT')
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(result.stdout, b'NTFS resident fixture\n')
        data = fixture()
        entries = [('Foo', 24, False, 6), ('fOO', 28, False, 7)]
        data[MFT+5*RECORD:MFT+6*RECORD] = record(5, [standard(), directory(5, entries)], directory=True)
        result = self.synthetic(data, 'read', '/FOO')
        self.assertEqual(result.returncode, 2)
        self.assertIn(b' -5', result.stderr)
        self.assertEqual(self.synthetic(data, 'read', '/Foo').stdout, b'hello\n')

    def test_empty_nonresident_file_and_sparse_offsets_above_four_gib(self):
        data = fixture()
        empty = nonresident(b'\0', 0, highest=2**64-1)
        data[MFT+24*RECORD:MFT+25*RECORD] = record(24, [standard(), empty])
        result = self.synthetic(data, 'read', '/hello.txt')
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(result.stdout, b'')
        data = fixture()
        virtual_size = 8*1024**3
        struct.pack_into('<Q', data, 40, virtual_size//512)
        stream = nonresident(b'\x11\x01\x1f\x03\x00\x00\x10\0',
                             2**32+CLUSTER, sparse=True, allocated=CLUSTER)
        data[MFT+26*RECORD:MFT+27*RECORD] = record(26, [standard(0x200), stream])
        image = self.work / 'large-sparse.img'
        with image.open('wb') as target:
            target.write(data)
            target.truncate(virtual_size)
        before = image.stat()
        result = self.probe('read', '/hole.bin', 2**32, 16, image=image)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(result.stdout, bytes(16))
        self.assertEqual(image.stat().st_mtime_ns, before.st_mtime_ns)
        with image.open('rb') as source:
            self.assertEqual(source.read(len(data)), data)

    def test_six_hundred_runs_across_extension_records(self):
        data = fixture()
        data.extend(bytes(8*1024*1024-len(data)))
        struct.pack_into('<Q', data, 40, len(data)//512)
        def pairs(first, count):
            value = bytearray(b'\x21\x01' + struct.pack('<h', 200+first*2))
            value.extend(b'\x11\x01\x02'*(count-1))
            return value + b'\0'
        entries = [(0x10, 1, 25, 0, ''), (0x80, 2, 25, 0, ''),
                   (0x80, 2, 17, 150, ''), (0x80, 2, 18, 375, '')]
        first = nonresident(pairs(0, 150), 600*CLUSTER, highest=149)
        data[MFT+25*RECORD:MFT+26*RECORD] = record(25, [standard(),
            resident(0x20, attribute_list(entries), instance=3), first])
        for number, start, count in ((17,150,225), (18,375,225)):
            extent = nonresident(pairs(start, count), 0, lowest=start, highest=start+count-1)
            data[MFT+number*RECORD:MFT+(number+1)*RECORD] = record(number, [extent], owner=REFERENCE|25)
        for index in range(600):
            start = (200+index*2)*CLUSTER
            data[start:start+CLUSTER] = bytes([index%256])*CLUSTER
        for index in (0,149,150,374,375,599):
            result = self.synthetic(data, 'read', '/fragmented.bin', index*CLUSTER+37, 17)
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertEqual(result.stdout, bytes([index%256])*17)


if __name__ == "__main__":
    unittest.main()
