# SPDX-License-Identifier: Apache-2.0
"""Count the declared ATA commands within the steady scene and visible save."""
from collections import Counter
from datetime import datetime
import gzip
import json
from pathlib import Path
import re
import sys

IDE = re.compile(r"(\S+) ide_bus_exec_cmd IDE exec cmd: bus (\S+); state (\S+); cmd (0x[0-9a-f]+)")
FLUSH = {0xe7, 0xea}
READ = {0x20, 0x24, 0x25, 0x29, 0xc8}
WRITE = {0x30, 0x34, 0x35, 0x39, 0xca}


def timestamp_ns(value):
    stamp = datetime.fromisoformat(value)
    return int(stamp.timestamp()) * 10**9 + stamp.microsecond * 1000


def phase_windows(work):
    events = [json.loads(line) for line in (work/'controller-events.jsonl').read_text().splitlines()]
    phases = {record['phase']: record['host_ns'] for record in events}
    measure = json.loads((work/'measurement.json').read_text())
    assert measure['eligible'] and phases['SAVING'] < phases['SAVE_RETURNED_TO_TITLE']
    return {
        'steady_scene': (measure['start_ns'], measure['end_ns']),
        'save_until_title': (phases['SAVING'], phases['SAVE_RETURNED_TO_TITLE']),
    }


def main():
    work = Path(sys.argv[1])
    windows = phase_windows(work)
    result = json.loads((work/'result.json').read_text())
    assert result['guest_poweroff'] and result['readonly_fsck'] == 0 and not result['forced']
    path = work/'virtio-resource.trace'
    flush_times, disk, first, last = {}, set(), None, None
    counts = {name: Counter() for name in windows}
    for name in windows:
        flush_times[name] = []
    source = path.open() if path.exists() else gzip.open(path.with_suffix('.trace.gz'), 'rt')
    with source:
        for raw in source:
            if ' ide_bus_exec_cmd ' not in raw:
                continue
            event = IDE.fullmatch(raw.rstrip('\n'))
            assert event, raw
            last = timestamp_ns(event[1])
            first = first or last
            opcode = int(event[4], 16)
            disk.add((event[2], event[3]))
            for name, (start, end) in windows.items():
                if start <= last < end:
                    counts[name][opcode] += 1
                    if opcode in FLUSH:
                        flush_times[name].append(last)

    assert len(disk) == 1, 'Expected the single boot disk'
    assert first <= min(start for start, _ in windows.values())
    assert max(end for _, end in windows.values()) <= last
    report = {}
    for name, (start, end) in windows.items():
        stats, flushes = counts[name], flush_times[name]
        report[name] = {
            'elapsed_seconds': round((end-start)/1e9, 3),
            'system_disk_commands': sum(stats.values()),
            'reads': sum(stats[op] for op in READ),
            'writes': sum(stats[op] for op in WRITE),
            'ata_flush_commands': len(flushes),
            'first_to_last_flush_seconds': round((flushes[-1]-flushes[0])/1e9, 3) if flushes else None,
            'command_counts': {hex(k): v for k, v in sorted(stats.items())},
        }
    (work/'ata-command-counts.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
