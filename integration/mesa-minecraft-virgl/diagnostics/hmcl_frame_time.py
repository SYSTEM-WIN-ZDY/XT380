#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Read periodic Minecraft 1.20.4 chart ledgers from a stopped HMCL test VM.

Use the existing MinecraftFrameTiming agent with -Dxj380.frameTiming.periodic=true.
Give only the game JVM the ASM export and -javaagent:agent.jar=/writable/new-file.
After the scene, allow several seconds of normal play for the writer to catch up.
Retain the test disk overlay when exiting QEMU. The default agent still produces
the shutdown-only Demo format consumed by minecraft_frame_time.py.

--clock takes a JSON object with before and after from minecraft_frame_time.guest_clock.
Bracket 61 seconds to center a complete 60-second sample. Screenshots, client identity
and scene settings must be checked separately. Guest wall time is diagnostic only.
"""

import argparse
import hashlib
import json
from pathlib import Path
from statistics import median
import struct
import zlib

from minecraft_frame_time import FRAME, counts_per_second, sample_bounds, summarize_intervals


SECOND = 1_000_000_000
MAGIC = b'XJ3MCFT2'
# Magic, process ID, frame index, count, nanoTime, currentTimeMillis, nanoTime, flags.
HEADER = struct.Struct('>8sQiiqqqI')
CRC = struct.Struct('>I')
MAX_BYTES = 8 * 1024 * 1024


def parse(raw, allow_truncated=False):
    """Return validated frame pairs and clock anchors from contiguous blocks."""
    pid = None
    rows, clocks = [], []
    pos = 0
    while pos < len(raw):
        if len(raw) - pos < HEADER.size:
            if not MAGIC.startswith(raw[pos:pos + len(MAGIC)]):
                raise ValueError(f'unrecognized trailing data at offset {pos}')
            break
        magic, task, first, size, lo, wall, hi, flags = HEADER.unpack_from(raw, pos)
        if magic != MAGIC or task <= 0 or (pid is not None and task != pid) or first != len(rows):
            raise ValueError(f'unrelated or discontinuous block at offset {pos}')
        if flags:
            raise ValueError('instrumentation failure, frame overflow or render thread change')
        if not 0 <= size <= 2048 or first + size > 262144 or not 0 < lo <= hi or wall <= 0:
            raise ValueError(f'invalid block metadata at offset {pos}')
        end = pos + HEADER.size + size * FRAME.size
        if end + CRC.size > len(raw):
            break
        if zlib.crc32(raw[pos:end]) != CRC.unpack_from(raw, end)[0]:
            raise ValueError(f'CRC mismatch at offset {pos}')
        if clocks and lo < clocks[-1][2]:
            raise ValueError('writer clock regressed')
        pid = task
        clocks.append((lo, wall, hi))
        rows.extend(FRAME.iter_unpack(raw[pos + HEADER.size:end]))
        if rows and rows[-1][0] > lo:
            raise ValueError('frame recorded after publication')
        pos = end + CRC.size
    if pos != len(raw) and not allow_truncated:
        raise ValueError('partial final block, verify scene coverage before using --allow-truncated')
    if not rows or rows[0][0] <= 0 or any(a[0] >= b[0] for a, b in zip(rows, rows[1:])):
        raise ValueError('missing chart frames or non-monotonic frame clock')
    return pid, rows, clocks, len(raw) - pos


def centered_start(clock, seconds):
    window = dict(clock)
    for name in ('before', 'after'):
        if any(type(window[name][key]) is not int for key in ('before_ns', 'after_ns', 'guest_ns')):
            raise ValueError('clock anchors must be integer nanoseconds')
    window.setdefault('start_monotonic_ns', window['before']['before_ns'])
    window.setdefault('end_monotonic_ns', window['after']['after_ns'])
    lo, hi = sample_bounds(window)
    slack = hi - lo - seconds * SECOND
    if slack < 0:
        raise ValueError('QMP window shorter than requested sample')
    return lo + slack // 2


def minimum_window_fps(stamps, start, end):
    """Lowest count over any full (t, t + 1 s] inside a validated sample."""
    if end - start < SECOND:
        raise ValueError('rolling FPS requires at least one second')
    # Counts can only decrease when a completion leaves the left edge.
    # Move both cursors forward, including timestamps exactly at the right edge.
    first = 0
    while first < len(stamps) and stamps[first] <= start:
        first += 1
    right = first
    minimum = len(stamps)
    while start + SECOND <= end:
        while right < len(stamps) and stamps[right] <= start + SECOND:
            right += 1
        minimum = min(minimum, right - first)
        if not minimum or first == len(stamps):
            break
        start = stamps[first]
        first += 1
    return minimum


def measure(rows, start, seconds):
    if type(seconds) is not int or not 1 <= seconds <= 3600:
        raise ValueError('sample duration must be 1 to 3600 whole seconds')
    end = start + seconds * SECOND
    result = summarize_intervals(rows, start, end)
    # The FPS counter covers exactly (start, end]. The duration distribution
    # uses the stricter three-hook rule in summarize_intervals at both edges.
    stamps = [stamp for stamp, _ in rows]
    bins = counts_per_second(stamps, start, seconds)
    result.update(seconds=seconds, completed=sum(bins), fps=sum(bins) / seconds, fps_by_second=bins,
                  seconds_at_least_60=sum(value >= 60 for value in bins),
                  rolling_min_fps=minimum_window_fps(stamps, start, end),
                  min_fps=min(bins), median_fps=median(bins), max_fps=max(bins))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ledger', type=Path)
    start = parser.add_mutually_exclusive_group()
    start.add_argument('--clock', type=Path, help='JSON with before/after guest_clock anchors')
    start.add_argument('--start-ns', type=int, help='explicit guest System.nanoTime window start')
    parser.add_argument('--seconds', type=int, default=60)
    parser.add_argument('--allow-truncated', action='store_true', help='ignore only an incomplete final block')
    args = parser.parse_args()
    try:
        with args.ledger.open('rb') as stream:
            raw = stream.read(MAX_BYTES + 1)
        if len(raw) > MAX_BYTES:
            raise ValueError('oversized periodic frame ledger')
        pid, rows, clocks, tail = parse(raw, args.allow_truncated)
        offsets = [wall * 1_000_000 - (lo + hi) // 2 for lo, wall, hi in clocks]
        result = {'client_pid': pid, 'ledger_sha256': hashlib.sha256(raw).hexdigest(),
                  'total_frames': len(rows), 'blocks': len(clocks), 'truncated_bytes': tail,
                  'first_ns': rows[0][0], 'last_ns': rows[-1][0],
                  'guest_realtime_minus_mono_ns': int(median(offsets)),
                  'guest_wall_offset_span_ns': max(offsets) - min(offsets),
                  'max_clock_pair_ns': max(hi - lo for lo, _, hi in clocks)}
        first = args.start_ns
        if args.clock:
            first = centered_start(json.loads(args.clock.read_text()), args.seconds)
        if first is not None:
            result['sample'] = measure(rows, first, args.seconds)
        print(json.dumps(result, indent=2))
    except (OSError, KeyError, TypeError, ValueError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
