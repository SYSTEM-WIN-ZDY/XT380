# SPDX-License-Identifier: Apache-2.0
"""Atomic names+inode+data batches: cancellation, capacity, counters, and crash media."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import test_native_ext4_attribute_batch as helper

ROOT, CORE = helper.ROOT, helper.CORE
run = helper.run


class NativeExt4SmallFilesTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ('clang++', 'mke2fs', 'debugfs', 'e2fsck'):
            if not shutil.which(tool):
                raise unittest.SkipTest(tool + ' required')
        cls.work = Path(tempfile.mkdtemp(prefix='xj380-small-files-', dir=os.environ.get('XJ380_TEST_TMPDIR')))
        cls.binary = cls.work / 'small-files'
        cls.environment = dict(os.environ, ASAN_OPTIONS='detect_leaks=0:abort_on_error=1:quarantine_size_mb=16',
                               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
        units = ('native', 'journal', 'write', 'directory_index', 'directory_hash', 'mapping', 'orphan',
                 'namespace', 'attributes', 'xattr')
        run('clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            *(CORE / (n + '.cpp') for n in units), ROOT / 'tests/native_ext4_small_files_harness.cpp',
            '-o', cls.binary)
        files = cls.work / 'files'
        for name in ['parent-a', 'parent-b']:
            (files / name).mkdir(parents=True)
            (files / name / 'existing').write_bytes(b'untouched')
        cls.fixture = cls.work / 'fixture.img'
        with cls.fixture.open('wb') as stream:
            stream.truncate(32 * 1024 * 1024)
        run('mke2fs', '-q', '-F', '-t', 'ext4', '-b', 4096, '-I', 256, '-O', '^orphan_file',
            '-E', 'lazy_itable_init=0,lazy_journal_init=0', '-d', files, cls.fixture)
        run('e2fsck', '-fn', cls.fixture)
        cls.report = {'work': str(cls.work), 'metrics': [], 'cuts': []}

    @classmethod
    def tearDownClass(cls):
        (cls.work / 'results.json').write_text(json.dumps(cls.report, indent=2) + '\n')
        print('\nSmall file batch evidence:', cls.work / 'results.json', flush=True)

    def command(self, mode, output, *arguments):
        return run(self.binary, self.fixture, output, mode, *arguments, env=self.environment)

    def test_01_normal_sizes_duplicates_and_last_error_cancel_whole_batch(self):
        image = self.work / 'bounds.img'
        self.command('bounds', image)
        run('e2fsck', '-fn', image)
        for name in ['parent-a', 'parent-b']:
            self.assertIn('untouched', run('debugfs', '-R', f'cat /{name}/existing', image))

    def test_02_capacity_cancel_and_split_retry(self):
        image = self.work / 'capacity.img'
        self.command('capacity', image)
        run('e2fsck', '-fn', image)

    def test_03_small_file_serial_vs_batched_io(self):
        for mode in ['serial', 'batched']:
            image = self.work / (mode + '.img')
            output = self.command(mode, image)
            metrics = json.loads(next(line[5:] for line in output.splitlines() if line.startswith('PERF ')))
            self.assertEqual(metrics['commits'], 256 if mode == 'serial' else 8)
            # Serial creation alternates between create and data slots. A
            # batch crosses the first inode-table boundary then stays level.
            clears = 129 if mode == 'serial' else 2
            self.assertEqual(metrics['flushes'], 4 * metrics['commits'] + clears)
            self.report['metrics'].append(metrics)
            run('e2fsck', '-fn', image)
            print(json.dumps(metrics), flush=True)

    def test_04_every_io_failure_partial_media_native_linux_atomicity(self):
        trace = self.command('trace', self.work / 'trace.img')
        events = [line.split()[1:] for line in trace.splitlines() if line.startswith('EVENT ')]
        for model in range(4):
            passed_before = len(self.report['cuts'])
            for index, event in enumerate(events):
                with self.subTest(model=model, cut=index, event=event):
                    prefix = self.work / 'cut'
                    output = self.command('cut', prefix, index, model)
                    state = next(line for line in output.splitlines() if line.startswith(('STATE ', 'REFUSED ')))
                    refused = state.startswith('REFUSED ')
                    crash, native = Path(str(prefix) + '.crash.img'), Path(str(prefix) + '.native.img')
                    if not refused:
                        run('e2fsck', '-fn', native)
                    super_torn = refused and event[0] == 'W' and int(event[1]) == 0
                    linux_primary_refusal = False
                    if super_torn:
                        digest = hashlib.sha256(crash.read_bytes()).digest()
                        result = subprocess.run(['e2fsck', '-fn', str(crash)], capture_output=True, timeout=120)
                        self.assertEqual(result.returncode, 8)
                        self.assertIn(b'Superblock checksum does not match', result.stdout + result.stderr)
                        self.assertEqual(hashlib.sha256(crash.read_bytes()).digest(), digest)
                    else:
                        digest = hashlib.sha256(crash.read_bytes()).digest()
                        result = subprocess.run(['e2fsck', '-fy', str(crash)], capture_output=True, timeout=120)
                        linux_primary_refusal = result.returncode == 8 and event[0] == 'W' and int(event[1]) == 0
                        if linux_primary_refusal:
                            # Native bootstrap can validate/replay the logged
                            # complete superblock even when this single-group
                            # image has no backup for Linux's initial CRC check.
                            self.assertIn(b'Superblock checksum does not match', result.stdout + result.stderr)
                            self.assertEqual(hashlib.sha256(crash.read_bytes()).digest(), digest)
                        else:
                            self.assertIn(result.returncode, (0, 1), result.stdout + result.stderr)
                            run('e2fsck', '-fn', crash)
                            linux = self.command('inspect', crash).strip()
                            if not refused:
                                self.assertEqual(state, linux)
                    self.report['cuts'].append({'model': model, 'cut': index, 'event': event, 'state': state,
                                                'native_refused_without_writes': refused,
                                                'independent_linux_fsck': not super_torn and not linux_primary_refusal,
                                                'linux_primary_crc_refusal': super_torn or linux_primary_refusal,
                                                'native_recovered_and_fsck': not refused})
                    crash.unlink()
                    if native.exists():
                        native.unlink()
            passed = len(self.report['cuts']) - passed_before
            print(f'model={model}: {passed}/{len(events)} atomic recovery or safe metadata rejection', flush=True)


if __name__ == '__main__':
    unittest.main()
