# SPDX-License-Identifier: Apache-2.0
"""Atomic bounded attribute batches: metrics, every I/O cut, native/Linux replay."""
import hashlib
import json
import os
import re
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / 'OpenXJ380/driver/fs/ext4'


def run(*arguments, accepted=(0,), **options):
    result = subprocess.run(list(map(str, arguments)), capture_output=True, timeout=120, **options)
    if result.returncode not in accepted:
        raise AssertionError(f'{arguments}: {result.returncode}\n{result.stdout.decode(errors="replace")}\n'
                             f'{result.stderr.decode(errors="replace")}')
    return result.stdout.decode(errors='replace')


class NativeExt4AttributeBatchTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ('clang++', 'mke2fs', 'debugfs', 'e2fsck'):
            if not shutil.which(tool):
                raise unittest.SkipTest(tool + ' is required')
        cls.work = Path(tempfile.mkdtemp(prefix='xj380-ext4-attribute-batch-',
                                       dir=os.environ.get('XJ380_TEST_TMPDIR')))
        cls.report = {'work': str(cls.work), 'metrics': [], 'cuts': [], 'checks': []}
        cls.environment = dict(os.environ, ASAN_OPTIONS='detect_leaks=0:abort_on_error=1:quarantine_size_mb=16',
                               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
        cls.binary = cls.work / 'attribute-batch'
        units = ('native', 'journal', 'write', 'directory_index', 'directory_hash', 'mapping', 'orphan',
                 'namespace', 'attributes', 'xattr')
        sources = [CORE / (unit + '.cpp') for unit in units]
        sources.append(ROOT / 'tests/native_ext4_attribute_batch_harness.cpp')
        cls.report['sources_sha256'] = {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest()
                                       for p in sources}
        run('clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', *sources, '-o', cls.binary)
        cls.files = cls.work / 'files'
        cls.files.mkdir()
        for i in range(1100):
            name = f'file-{i:04}'
            path = cls.files / name
            path.write_bytes(('payload-' + name).encode())
            path.chmod(0o644)
        (cls.files / 'locked').write_bytes(b'immutable')

    @classmethod
    def tearDownClass(cls):
        (cls.work / 'results.json').write_text(json.dumps(cls.report, indent=2) + '\n')
        print('\nAttribute batch evidence:', cls.work / 'results.json', flush=True)

    def fixture(self, block):
        image = self.work / f'fixture-{block}.img'
        if not image.exists():
            with image.open('wb') as stream:
                stream.truncate(32 * 1024 * 1024)
            # Explicitly disable orphan_file when supported. Older e2fsprogs
            # cannot create it and rejects the unknown disable option too.
            args = ['mke2fs', '-q', '-F', '-t', 'ext4', '-b', block, '-I', 256,
                    '-E', 'lazy_itable_init=0,lazy_journal_init=0', '-d', self.files]
            result = subprocess.run(list(map(str, [*args, '-O', '^orphan_file', image])), capture_output=True)
            if result.returncode and b'Invalid filesystem option set' in result.stderr:
                run(*args, image)
            elif result.returncode:
                raise AssertionError(result.stderr.decode())
            stat = run('debugfs', '-R', 'stat /locked', image)
            flags = int(re.search(r'Flags:\s*(0x[0-9a-fA-F]+)', stat)[1], 16)
            run('debugfs', '-w', '-R', f'set_inode_field /locked flags {flags | 0x10:#x}', image)
            run('e2fsck', '-fn', image)
        return image

    def command(self, block, mode, output, *arguments):
        return run(self.binary, self.fixture(block), output, mode, *arguments, env=self.environment)

    @staticmethod
    def performance(output):
        return json.loads(next(line[5:] for line in output.splitlines() if line.startswith('PERF ')))

    def test_01_capacity_semantics_and_canceled_batches(self):
        for block in (1024, 2048, 4096):
            with self.subTest(block=block):
                image = self.work / f'bounds-{block}.img'
                output = self.command(block, 'bounds', image)
                metrics = self.performance(output)
                self.assertEqual(metrics['commits'], 1)
                self.assertEqual(metrics['peak'], 64 if block == 4096 else 16)
                self.assertEqual(metrics['flushes'], 5)
                run('e2fsck', '-fn', image)
                self.report['checks'].append({'block': block, 'bounds': metrics})

    def test_02_optional_instrumentation_preserves_identical_media(self):
        profiled, ordinary = self.work / 'profiled.img', self.work / 'unprofiled.img'
        self.command(4096, 'normal', profiled)
        self.command(4096, 'unprofiled', ordinary)
        self.assertEqual(hashlib.sha256(profiled.read_bytes()).digest(),
                         hashlib.sha256(ordinary.read_bytes()).digest())
        self.report['checks'].append('optional clock/counters preserve byte-identical on-disk writes')

    def test_03_serial_vs_batch_operation_counts(self):
        for mode in ('serial', 'batched'):
            image = self.work / (mode + '.img')
            metrics = self.performance(self.command(4096, mode, image))
            self.assertEqual(metrics['attributes'], 1024)
            self.assertEqual(metrics['commits'], 1024 if mode == 'serial' else 16)
            # Equal-sized inode-table updates reuse the first commit slot.
            self.assertEqual(metrics['flushes'], 4 * metrics['commits'] + 1)
            run('e2fsck', '-fn', image)
            self.report['metrics'].append(metrics)
            print(json.dumps(metrics), flush=True)

    def test_04_every_write_flush_cut_partial_media_and_independent_linux_replay(self):
        trace = self.command(4096, 'trace', self.work / 'trace.img')
        events = [line.split()[1:] for line in trace.splitlines() if line.startswith('EVENT ')]
        self.assertGreater(len(events), 6)
        for model in range(4):
            passed_before = len(self.report['cuts'])
            for index, event in enumerate(events):
                with self.subTest(model=model, cut=index, event=event):
                    prefix = self.work / 'cut'
                    output = self.command(4096, 'cut', prefix, index, model)
                    native_state = next(line for line in output.splitlines()
                                        if line.startswith(('STATE ', 'REFUSED ')))
                    refused = native_state.startswith('REFUSED ')
                    crash, native = Path(str(prefix) + '.crash.img'), Path(str(prefix) + '.native.img')
                    if not refused:
                        run('e2fsck', '-fn', native)
                    # Linux alone replays the untouched durable crash snapshot;
                    # it never receives the result of native recovery.
                    superblock_torn = refused and event[0] == 'W' and int(event[1]) == 0
                    if superblock_torn:
                        # A single-group image has no backup superblock. Both
                        # implementations must refuse its torn primary checksum;
                        # recovery cannot manufacture a trustworthy replacement.
                        digest = hashlib.sha256(crash.read_bytes()).digest()
                        result = subprocess.run(['e2fsck', '-fn', str(crash)], capture_output=True, timeout=120)
                        self.assertEqual(result.returncode, 8)
                        self.assertIn(b'Superblock checksum does not match', result.stdout + result.stderr)
                        self.assertEqual(hashlib.sha256(crash.read_bytes()).digest(), digest)
                    else:
                        run('e2fsck', '-fy', crash, accepted=(0, 1))
                        run('e2fsck', '-fn', crash)
                        linux_state = self.command(4096, 'inspect', crash).strip()
                        if not refused:
                            self.assertEqual(linux_state, native_state)
                    self.report['cuts'].append({'model': model, 'cut': index, 'event': event,
                                                'state': native_state, 'native_fsck': not refused,
                                                'native_refused_without_writes': refused,
                                                'linux_independent_replay_fsck': not superblock_torn,
                                                'linux_rejected_torn_superblock_without_writes': superblock_torn})
                    crash.unlink()
                    if native.exists():
                        native.unlink()
            passed = len(self.report['cuts']) - passed_before
            print(f'model={model}: {passed}/{len(events)} write/flush cuts preserved atomicity '
                  'or safely refused torn metadata', flush=True)


if __name__ == '__main__':
    unittest.main()
