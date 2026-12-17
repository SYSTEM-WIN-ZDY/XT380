#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure QEMU SDL swap completions in <name>Start / <name>End windows."""

import argparse
import csv
import json
from pathlib import Path
import re
from statistics import median


# The event writer samples the two clocks back to back. Reject clock steps
# larger than 1 ms instead of assigning completions to uncertain windows.
MAX_CLOCK_SPAN_NS = 1_000_000
SCOPE = ('QEMU SDL_GL_SwapWindow returns within [start, end), including any desktop updates. '
         'These counts do not measure Minecraft FPS or physical display refresh.')


def windows(events):
    starts, pairs, offsets = {}, {}, []
    previous = (0, 0)
    for number, line in enumerate(events, 1):
        row = json.loads(line)
        if (not isinstance(row, list) or len(row) != 3 or not isinstance(row[0], str) or not row[0]
                or any(type(value) is not int or value <= 0 for value in row[1:])):
            raise ValueError(f'invalid event at line {number}')
        label, wall, mono = row
        if wall < previous[0] or mono < previous[1]:
            raise ValueError(f'event clock went backwards at {label}')
        previous = wall, mono
        offsets.append(wall - mono)
        match = re.fullmatch(r'(.*)(Start|End)', label)
        if not match:
            continue
        name, edge = match.groups()
        if not name or name in pairs:
            raise ValueError(f'empty or duplicate phase at {label}')
        if edge == 'Start':
            if name in starts:
                raise ValueError(f'duplicate {label}')
            starts[name] = wall, mono
        else:
            if name not in starts:
                raise ValueError(f'unmatched {label}')
            begin, tick = starts.pop(name)
            if wall <= begin or mono <= tick:
                raise ValueError(f'empty phase {name}')
            pairs[name] = begin, wall, mono - tick
    if starts or not pairs:
        raise ValueError(f'missing complete phase boundaries, open phases: {list(starts)}')
    span = max(offsets) - min(offsets)
    if span > MAX_CLOCK_SPAN_NS:
        raise ValueError(f'realtime/monotonic clock offset varied by {span} ns')
    return pairs, span


def measurements(timing):
    header = re.fullmatch(r'SDL_TIMING_V1 pid=([1-9][0-9]*) attempted=([1-9][0-9]*)', timing.readline().strip())
    if not header or timing.readline().strip() != 'phase,realtime_ns,duration_ns,argument,result':
        raise ValueError('invalid SDL_TIMING_V1 header')
    pid, attempted = map(int, header.groups())
    swaps = []
    first, last, count = None, 0, 0
    for count, row in enumerate(csv.reader(timing, strict=True), 1):
        if len(row) != 5 or row[0] not in ('make_current', 'swap_window', 'set_swap_interval'):
            raise ValueError(f'invalid SDL record {count}')
        start, duration, _, _ = map(int, row[1:])
        if start <= 0 or duration < 0:
            raise ValueError(f'invalid SDL timestamp at record {count}')
        end = start + duration
        first = start if first is None else min(first, start)
        last = max(last, end)
        if row[0] == 'swap_window':
            swaps.append((end, duration))
    if count != attempted:
        raise ValueError(f'incomplete SDL probe: attempted {attempted}, recorded {count}')
    # SDL calls can overlap on different threads. Use return time, not CSV order.
    return pid, attempted, first, last, sorted(swaps)


def stats_ms(values, *, intervals=False):
    ordered = sorted(values)

    def nearest_rank(percent):
        rank = (len(ordered) * percent + 99) // 100
        return ordered[rank - 1] / 1e6 if ordered else None

    result = {'median': median(ordered) / 1e6 if ordered else None, 'p95': nearest_rank(95)}
    if intervals:
        result.update(p99=nearest_rank(99), max=ordered[-1] / 1e6 if ordered else None)
    return result


def summarize(directory):
    with (directory / 'events.jsonl').open(encoding='utf-8') as events:
        pairs, span = windows(events)
    with (directory / 'timing.csv').open(encoding='ascii', newline='') as timing:
        pid, attempted, first, last, swaps = measurements(timing)
    phases = {}
    for name, (start, end, elapsed) in pairs.items():
        if start < first or end > last:
            raise ValueError(f'{name} outside SDL probe coverage')
        sample = [(when, cost) for when, cost in swaps if start <= when < end]
        gaps = [b[0] - a[0] for a, b in zip(sample, sample[1:])]
        # A long interval can precede entry into SDL. Do not attribute that
        # time to a particular component. Overlapping calls have no such gap.
        before = [max(0, gap - cost) for gap, (_, cost) in zip(gaps, sample[1:])]
        phases[name] = {
            'duration_s': elapsed / 1e9, 'clock_drift_ns': (end - start) - elapsed,
            'swaps': len(sample), 'swaps_per_second': len(sample) * 1_000_000_000 / elapsed,
            'interval_ms': stats_ms(gaps, intervals=True),
            'over_50_ms': sum(gap > 50_000_000 for gap in gaps),
            'over_100_ms': sum(gap > 100_000_000 for gap in gaps),
            'previous_return_to_call_ms': stats_ms(before, intervals=True),
            'previous_return_to_call_over_100_ms': sum(gap > 100_000_000 for gap in before),
            'swap_call_ms': stats_ms(cost for _, cost in sample),
        }
    return {'directory': str(directory), 'pid': pid, 'attempted': attempted,
            'clock_offset_span_ns': span, 'phases': phases}


def main():
    parser = argparse.ArgumentParser(description=__doc__, epilog=SCOPE)
    parser.add_argument('directories', nargs='+', type=Path, help='directory containing events.jsonl and timing.csv')
    runs = []
    for directory in parser.parse_args().directories:
        try:
            runs.append(summarize(directory))
        except (OSError, ValueError, csv.Error) as error:
            parser.error(f'{directory}: {error}')
    print(json.dumps({'scope': SCOPE, 'runs': runs}, indent=2))


if __name__ == '__main__':
    main()
