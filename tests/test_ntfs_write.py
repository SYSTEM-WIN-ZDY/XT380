# SPDX-License-Identifier: Apache-2.0
"""Experimental overwrite uses original fixtures and an independent crash model."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

from ntfs_fixture import (CLUSTER, MFT, RECORD, REFERENCE, attribute_list, directory,
                          fixture, nonresident, record, resident, standard, with_extension)

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT/'OpenXJ380/driver/fs/ntfs'


def write_fixture():
    image = with_extension(fixture())
    numbers = [*range(12), 17, *range(24, 29)]
    bitmap = sum(1 << number for number in numbers).to_bytes(4, 'little')
    records = {
        0: record(0, [nonresident(b'\x11\x08\x04\0', 8*CLUSTER), resident(0xb0, bitmap)]),
        1: record(1, [standard(), nonresident(b'\x11\x01\x78\0', CLUSTER)]),
        4: record(4, [standard(), resident(0x80, b'')]),
        6: record(6, [standard(), resident(0x80, b'\xff'*16)]),
        7: record(7, [standard(), nonresident(b'\x11\x04\x00\0', 4*CLUSTER)]),
        8: record(8, [standard(), resident(0x80, b'')]),
        9: record(9, [standard(), resident(0x80, b'')]),
        11: record(11, [standard(), directory(11, [])], directory=True),
    }
    for number, value in records.items():
        image[MFT+number*RECORD:MFT+(number+1)*RECORD] = value
    return image


class NtfsWriteTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix='xj380-ntfs-write-')
        cls.work = Path(cls.temporary.name)
        cls.binary = cls.work/'writer'
        subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-I', str(CORE),
                        str(CORE/'native.cpp'), str(CORE/'names.cpp'),
                        str(ROOT/'tests/native_ntfs_write_harness.cpp'), '-o', str(cls.binary)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def run_write(self, data, offset=4090, length=30, mode='ok', name='fragmented.bin', persist=False):
        image = self.work/'test.img'
        image.write_bytes(data)
        result = subprocess.run([str(self.binary), str(image), name, str(offset), str(length), '0xb6', mode,
                                 'persist' if persist else 'lose'], capture_output=True, timeout=30,
                                env={**os.environ, 'ASAN_OPTIONS':'detect_leaks=1:abort_on_error=1',
                                     'UBSAN_OPTIONS':'halt_on_error=1:print_stacktrace=1'})
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))
        return json.loads(result.stdout), image.read_bytes()

    def expected(self, data, offset=4090, length=30):
        expected = bytearray(data)
        for i in range(length):
            logical = offset+i
            physical = (30 if logical < CLUSTER else 28)*CLUSTER + logical % CLUSTER
            expected[physical] = 0xb6
        return expected

    def test_fragmented_unaligned_overwrite_changes_only_requested_data(self):
        data = write_fixture()
        for offset, length in ((0, 1), (511, 3), (4090, 30), (512, 512), (5990, 10), (6000, 0)):
            with self.subTest(offset=offset, length=length):
                status, actual = self.run_write(data, offset, length)
                self.assertEqual(status['result'], 0, status)
                self.assertEqual(status['completed'], length)
                self.assertEqual(status['flushes'], int(length != 0))
                self.assertEqual(actual, self.expected(data, offset, length))

    def test_readonly_vdl_eof_sparse_resident_and_size_limits_reject_before_write(self):
        data = write_fixture()
        for options, error in (({'mode':'readonly'}, -30), ({'offset':5990,'length':11}, -27),
                               ({'offset':8192,'length':1}, -27), ({'name':'hello.txt'}, -95),
                               ({'name':'hole.bin'}, -95), ({'length':1024*1024+1}, -95)):
            with self.subTest(options=options):
                status, actual = self.run_write(data, **options)
                self.assertEqual(status['result'], error, status)
                self.assertEqual((status['writes'], status['flushes'], status['completed']), (0,0,0))
                self.assertEqual(actual, data)

    def test_crosslinks_metadata_aliases_and_unallocated_clusters_are_refused(self):
        for kind in ('mft', 'other-file', 'unallocated', 'record-bit', 'duplicate-run', 'mirror-bpb', 'boot-bpb'):
            data = write_fixture()
            if kind in ('mft', 'other-file'):
                lcn = 4 if kind == 'mft' else 31
                extent = nonresident(b'\x11\x01'+bytes([lcn])+b'\0', 0, lowest=1, highest=1)
                data[MFT+17*RECORD:MFT+18*RECORD] = record(17, [extent], owner=REFERENCE|25)
            elif kind == 'duplicate-run':
                extent = nonresident(b'\x11\x01\x1e\0', 0, lowest=1, highest=1)
                data[MFT+17*RECORD:MFT+18*RECORD] = record(17, [extent], owner=REFERENCE|25)
            elif kind in ('mirror-bpb', 'boot-bpb'):
                # Corrupt both mappings; the BPB location must remain guarded.
                lcn = 120 if kind == 'mirror-bpb' else 1
                number = 1 if kind == 'mirror-bpb' else 7
                data[MFT+number*RECORD:MFT+(number+1)*RECORD] = record(number, [standard(),
                    nonresident(b'\x11\x01\x64\0', CLUSTER)])
                data[MFT+17*RECORD:MFT+18*RECORD] = record(17, [
                    nonresident(b'\x11\x01'+bytes([lcn])+b'\0', 0, lowest=1, highest=1)], owner=REFERENCE|25)
            elif kind == 'unallocated':
                allocation = bytearray(b'\xff'*16)
                allocation[30//8] &= ~(1 << (30%8))
                data[MFT+6*RECORD:MFT+7*RECORD] = record(6, [standard(), resident(0x80, allocation)])
            else:
                numbers = [*range(12), *range(24,29)]
                bitmap = sum(1 << n for n in numbers).to_bytes(4, 'little')
                data[MFT:MFT+RECORD] = record(0, [nonresident(b'\x11\x08\x04\0', 8*CLUSTER),
                                                  resident(0xb0, bitmap)])
            status, actual = self.run_write(data)
            self.assertEqual(status['result'], -5, (kind, status))
            self.assertEqual((status['writes'], status['flushes']), (0,0))
            self.assertEqual(actual, data)

    def test_failed_reads_torn_writes_and_failed_flushes_lock_session(self):
        data = write_fixture()
        allowed = self.expected(data)
        baseline, _ = self.run_write(data)
        modes = [f'read:{number}' for number in range(1, baseline['reads']+1)]
        modes += [f'write:{number}' for number in range(1, baseline['writes']+1)] + ['flush:1']
        for mode in modes:
            for persist in (False, True):
                with self.subTest(mode=mode, persist=persist):
                    status, actual = self.run_write(data, mode=mode, persist=persist)
                    self.assertEqual(status['result'], -5, status)
                    self.assertEqual(status['completed'], 0)
                    self.assertEqual((status['retry'], status['sync'], status['read']), (-5,-5,-5))
                    self.assertTrue(status['quiet'])
                    self.assertTrue(all(c == a or c == b for a,b,c in zip(data, allowed, actual)))
                    if not persist:
                        self.assertEqual(actual, data)

    def test_real_host_formatted_volume_is_readable_by_independent_tools_after_overwrite(self):
        for tool in ('mkntfs', 'ntfscp', 'ntfscat'):
            if not shutil.which(tool): self.skipTest('missing separate host tool '+tool)
        image = self.work/'real.img'
        with image.open('wb') as output: output.truncate(32*1024*1024)
        subprocess.run(['mkntfs','-F','-Q',str(image)],check=True,capture_output=True)
        data = bytes(i%251 for i in range(12000))
        source = self.work/'source'
        source.write_bytes(data)
        subprocess.run(['ntfscp',str(image),str(source),'/data.bin'],check=True,capture_output=True)
        status, actual = self.run_write(image.read_bytes(), name='data.bin')
        self.assertEqual(status['result'], 0, status)
        result = subprocess.run(['ntfscat',str(self.work/'test.img'),'/data.bin'],check=True,capture_output=True)
        self.assertEqual(result.stdout, data[:4090]+b'\xb6'*30+data[4120:])
        # All observable changes must be exactly the 30 data bytes, including
        # no incidental metadata/timestamp/dirty-bit or bitmap updates.
        before = image.read_bytes()
        self.assertEqual(sum(a != b for a,b in zip(before, actual)), 30)


if __name__ == '__main__': unittest.main()
