#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Repeat Windows/driver interoperability and crash recovery on owned disk copies.

The Windows test environment is WinPE, not an installed desktop Windows VM.
Sources and installation media are read only; no host block device is accepted.
The separate MSVC agent and hosted adapters never become kernel dependencies.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

from ntfs_windows_image import extract, native_manifest, replace, windows_manifest
from ntfs_metadata_fixture import attributes, record, runs
from run_ntfs_windows import ROOT, save, sha


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--media', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True, help='new directory on a Windows drive')
    parser.add_argument('--seed-case', type=Path, help='reuse an unchanged successful seed case as a read-only source')
    parser.add_argument('--backend', choices=('qemu', 'vmware'), default='vmware')
    parser.add_argument('--vnc-port', type=int, default=5958)
    parser.add_argument('--crash-iteration', type=int, default=512)
    parser.add_argument('--native-wal-only', action='store_true', help='reproduce the native-WAL interoperability gate only')
    parser.add_argument('--native-faults', action='store_true', help='also hand native publication/home-write cuts to Windows')
    parser.add_argument('--qemu-vfs', action='store_true', help='also test the actual XJ380 AHCI/NVMe VFS')
    args = parser.parse_args()
    assert not (ROOT / '.dontclean').exists(), 'workspace is in use'
    work = args.work.resolve()
    assert not work.exists() and re.match(r'^/mnt/[a-z]/', str(work)), 'fresh Windows-drive directory required'
    media = args.media.resolve(strict=True)
    assert media.is_file() and media.suffix.lower() == '.iso'
    work.mkdir(parents=True, exist_ok=False)
    result = {'passed': False, 'environment': 'Windows WinPE; 512-byte logical sectors; 4096-byte clusters',
              'media_sha256': sha(media), 'checks': {}}
    sources = {}
    environment = {**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1:quarantine_size_mb=16',
                   'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'}

    def command(label, command):
        print('Windows acceptance:', label, flush=True)
        with (work / (label + '.log')).open('xb') as output:
            subprocess.run([str(item) for item in command], cwd=ROOT, env=environment,
                           stdout=output, stderr=subprocess.STDOUT, check=True)
        return (work / (label + '.log')).read_text(errors='replace')

    def clone(source, destination):
        sources.setdefault(source, sha(source))
        with source.open('rb') as original, destination.open('xb') as output:
            shutil.copyfileobj(original, output, 1024 * 1024)

    def windows(label, phase, source=None, nonce=None):
        case = work / label
        invocation = [sys.executable, ROOT / 'tests/run_ntfs_windows.py', '--media', media,
                      '--work', case, '--backend', args.backend, '--phase', phase,
                      '--vnc-port', args.vnc_port, '--crash-iteration', args.crash_iteration]
        if source:
            sources.setdefault(source, sha(source))
            invocation += ['--source', source, '--nonce', nonce]
        command(label, invocation)
        report = json.loads((case / 'result.json').read_text())
        assert report['passed'], report
        return case, report

    def compare(label, volume, report):
        actual = native_manifest(harness, reader, volume)
        expected = windows_manifest(report)
        save(work / (label + '.comparison.json'), {'native': actual, 'windows': expected})
        result['checks'][label] = {'passed': actual == expected, 'native_entries': len(actual), 'windows_entries': len(expected)}
        assert actual == expected, {'missing_in_Windows': sorted(actual.keys() - expected.keys()),
                                    'extra_in_Windows': sorted(expected.keys() - actual.keys()),
                                    'changed': sorted(name for name in actual.keys() & expected.keys() if actual[name] != expected[name])}
        return actual

    try:
        core = ROOT / 'OpenXJ380/driver/fs/ntfs'
        command('source-policy', [sys.executable, ROOT / 'OpenXJ380/tools/check_ntfs_sources.py'])
        result['implementation_sha256'] = json.loads((core / 'SOURCE.json').read_text())['sources']
        common = ['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                  '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-I', core]
        implementation = [core / name for name in ('native.cpp', 'names.cpp', 'journal.cpp', 'write.cpp',
                                                  'recovery.cpp', 'recovery_actions.cpp')]
        harness, reader, matrix = [work / name for name in ('native', 'reader', 'matrix')]
        command('build-native', common + implementation + [ROOT / 'tests/ntfs_windows_harness.cpp', '-o', harness])
        command('build-reader', common + [core / 'native.cpp', core / 'names.cpp',
                                          ROOT / 'tests/native_ntfs_harness.cpp', '-o', reader])
        command('build-matrix', common + implementation + [ROOT / 'tests/native_ntfs_metadata_harness.cpp', '-o', matrix])
        if args.seed_case:
            seed = args.seed_case.resolve(strict=True)
            seed_report = json.loads((seed / 'result.json').read_text())
            assert seed_report['passed'] and seed_report['phase'] == 'seed' and seed_report['sector_size'] == 512
            assert seed_report['termination'] == 'Windows-wpeutil-shutdown'
            assert [entry['code'] for entry in seed_report['events'] if entry.get('event') == 'chkdsk'] == [0]
        else:
            seed, seed_report = windows('seed', 'seed')
        nonce = json.loads((seed / 'input.json').read_text())['nonce']
        source = seed / 'disk.img'
        sources[source] = sha(source)
        clean = work / 'windows-clean-volume.img'
        extract(source, clean)
        compare('windows-to-native', clean, seed_report)

        if not args.native_wal_only:
            native = work / 'native-volume.img'
            clone(clean, native)
            events = [json.loads(line) for line in command('native-interop', [harness, native, 'interop']).splitlines()]
            assert events[-1]['result'] == 0
            native_disk = work / 'native-disk.img'
            replace(source, native, native_disk)
            roundtrip, report = windows('roundtrip', 'native-core', native_disk, nonce)
            returned = work / 'windows-return-volume.img'
            extract(roundtrip / 'disk.img', returned)
            compare('native-Windows-native', returned, report)

            crash, crash_report = windows('crash', 'crash', source, nonce)
            assert crash_report['termination'] == 'host-hard-stop-during-Windows-metadata-workload'
            _, oracle = windows('windows-recovery', 'manifest', crash / 'disk.img', nonce)
            dirty = work / 'windows-crash-volume.img'
            extract(crash / 'disk.img', dirty)
            recovered = work / 'native-recovered-volume.img'
            clone(dirty, recovered)
            events = [json.loads(line) for line in command('native-recovery', [harness, recovered, 'recover']).splitlines()]
            assert events[-1]['result'] == 0
            compare('Windows-log-native-recovery-vs-Windows', recovered, oracle)
            cuts = json.loads(command('real-log-recovery-matrix', [matrix, dirty, 'recover-matrix']))
            assert cuts['cases'] and cuts['recovery_cases']
            result['checks']['real-log-all-fault-cuts'] = cuts
            recovered_disk = work / 'native-recovered-disk.img'
            replace(crash / 'disk.img', recovered, recovered_disk)
            _, checked = windows('recovered-back-to-Windows', 'manifest', recovered_disk, nonce)
            compare('recovered-Windows-chkdsk', recovered, checked)

        if args.qemu_vfs:
            output = command('qemu-vfs', [sys.executable, ROOT / 'tests/run_ntfs_qemu.py',
                                         '--metadata-write', '--windows-disk', source])
            qemu = Path(re.search(r'NTFS QEMU artifacts: (.+)', output)[1])
            vfs_case, vfs_report = windows('vfs-back-to-Windows', 'native-vfs', qemu / 'nvme.img', nonce)
            vfs_return = work / 'vfs-Windows-return-volume.img'
            extract(vfs_case / 'disk.img', vfs_return)
            compare('kernel-VFS-Windows', vfs_return, vfs_report)

        # A committed native WAL with interrupted home writes must also be
        # replayable by Windows, rather than merely by our own implementation.
        native_dirty = work / 'native-dirty-volume.img'
        clone(clean, native_dirty)
        cut = json.loads(command('native-commit-cut', [matrix, native_dirty, 'prepare-recovery', 'flush:6', 'persist']))
        assert cut['result'] == -5 and cut['failed']
        native_expected = work / 'native-dirty-expected.img'
        clone(native_dirty, native_expected)
        command('native-dirty-recovery', [harness, native_expected, 'recover'])
        native_dirty_disk = work / 'native-dirty-disk.img'
        replace(source, native_dirty, native_dirty_disk)
        _, native_oracle = windows('Windows-replays-native-WAL', 'manifest', native_dirty_disk, nonce)
        compare('native-WAL-Windows-recovery', native_expected, native_oracle)

        if args.native_faults:
            # Derive cuts from actual I/O rather than relying on historic
            # ordinals. This operation creates an empty file: every write
            # outside $LogFile is a metadata home write after publication.
            baseline = work / 'native-fault-baseline.img'
            clone(clean, baseline)
            trace = [json.loads(line) for line in
                     command('native-fault-trace', [matrix, baseline, 'prepare-recovery', 'trace']).splitlines()]
            assert trace[0]['result'] == 0 and trace[0]['open'] == 0
            data = clean.read_bytes()
            _, log_record = record(data, 2)
            log_attribute = next(value for _, value in attributes(log_record)
                                 if int.from_bytes(value[:4], 'little') == 0x80)
            mapping = list(runs(log_attribute))
            del data
            extents = [(lcn * 4096, (lcn + count) * 4096) for _, lcn, count in mapping]
            restart_offsets = [lcn * 4096 + (page - vcn) * 4096 for page in (0, 1)
                               for vcn, lcn, count in mapping if vcn <= page < vcn + count]
            io = trace[1:]
            homes = [index for index, event in enumerate(io) if event['event'] == 'write' and
                     not any(begin <= event['offset'] and event['offset'] + event['length'] <= end
                             for begin, end in extents)]
            assert homes, 'metadata home writes must be observed'
            dirty_restarts = [index for index in range(homes[0]) if io[index]['event'] == 'write' and
                              io[index]['offset'] in restart_offsets][-2:]
            assert len(dirty_restarts) == 2 and all(io[index]['length'] == 4096 for index in dirty_restarts)
            home_flush = next(index for index in range(homes[-1] + 1, len(io)) if io[index]['event'] == 'flush')
            clean_restart = next(index for index in range(home_flush + 1, len(io))
                                 if io[index]['event'] == 'write' and io[index]['offset'] in restart_offsets)
            with baseline.open('rb') as disk:
                index_home = None
                for index in homes:
                    disk.seek(io[index]['offset'])
                    if disk.read(4) == b'INDX':index_home = index;break
            assert index_home is not None, 'the Windows seed must exercise an external index'
            cases = [('torn-first-dirty-restart', dirty_restarts[0], True, False),
                     ('torn-second-dirty-restart', dirty_restarts[1], True, True),
                     ('torn-first-home', homes[0], True, True),
                     ('torn-index-home', index_home, True, True),
                     ('torn-last-home', homes[-1], True, True),
                     ('home-flush-lost', home_flush, False, True),
                     ('home-flush-retained', home_flush, True, True),
                     ('torn-first-clean-restart', clean_restart, True, True)]
            save(work / 'native-fault-boundaries.json', {'log_extents': extents, 'io': io,
                 'cases': [{'name': name, 'io': io[index], 'persist': persist, 'expect_committed': committed}
                           for name, index, persist, committed in cases]})
            for name, index, persist, committed in cases:
                event = io[index]
                volume = work / (name + '-volume.img')
                clone(clean, volume)
                status = json.loads(command(name + '-cut', [matrix, volume, 'prepare-recovery',
                                    event['event'] + ':' + str(event['ordinal'])] + (['persist'] if persist else [])))
                assert status['result'] == -5 and status['failed'], status
                disk = work / (name + '-disk.img')
                replace(source, volume, disk)
                checked_case, checked = windows(name, 'manifest', disk, nonce)
                expected = native_expected if committed else clean
                compare(name + '-Windows', expected, checked)
                returned = work / (name + '-Windows-return.img')
                extract(checked_case / 'disk.img', returned)
                compare(name + '-native-readback', returned, checked)
            cuts = json.loads(command('native-all-fault-cuts', [matrix, clean, 'matrix', 'create']))
            assert cuts['cases'] and cuts['recovery_cases']
            result['checks']['native-all-fault-cuts'] = cuts

        result['passed'] = True
    except Exception as error:
        result['failure'] = str(error)
        raise
    finally:
        unchanged = sha(media) == result['media_sha256'] and all(sha(path) == value for path, value in sources.items())
        result['sources_unchanged'] = unchanged
        if not unchanged:result['passed'] = False
        save(work / 'acceptance.json', result)
        assert unchanged, 'an input changed'
    print('Windows acceptance PASS:', work / 'acceptance.json', flush=True)


if __name__ == '__main__':
    main()
