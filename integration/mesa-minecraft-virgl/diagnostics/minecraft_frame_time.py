# SPDX-License-Identifier: Apache-2.0
"""Read the Minecraft chart's frame durations from one pinned Demo sample."""

from bisect import bisect_right
import hashlib
import json
import math
from pathlib import Path
import re
import statistics
import struct
import subprocess
import time


AGENT = '/usr/share/minecraft-client/1.20.4/xj380-frame-timing.jar'
LEDGER = '/users/guiapp/.local/share/minecraft/1.20.4/xj380-frame-times.bin'
MAGIC = b'XJ3MCFT1'
HEADER = struct.Struct('>8sQIB')
FRAME = struct.Struct('>qq')
MAX_BYTES = HEADER.size + 262144 * FRAME.size


def launcher_with_frame_timing(launcher):
    marker = b'exec /usr/bin/java17 '
    if launcher.count(marker) != 1:
        raise ValueError('Expected one Java invocation in the sealed launcher')
    arguments = ('--add-exports=java.base/jdk.internal.org.objectweb.asm=ALL-UNNAMED '
                 f'-javaagent:{AGENT}={LEDGER} ')
    return launcher.replace(marker, marker + arguments.encode('ascii'))


def clock_anchor(kernel):
    text = subprocess.check_output(['nm', '-S', '--defined-only', str(kernel)], text=True)
    matches = re.findall(r'^([0-9a-f]+) 0*8 b _ZL12hpetBootNano$', text, re.M)
    if len(matches) != 1:
        raise ValueError('Expected one HPET boot anchor in the pinned kernel')
    return int(matches[0], 16)


def guest_clock(trial, anchor):
    def read(command, address):
        before = time.monotonic_ns()
        reply, = trial.commands([f'{command} {address:#x}'], delay=0)
        after = time.monotonic_ns()
        value = re.search(fr'(?m)^\s*(?:0x)?0*{address:x}:\s+(?:0x)?([0-9a-f]+)[ \t]*\r?$', reply)
        if not value:
            raise ValueError(f'The owned QEMU did not return the clock word at {address:#x}')
        return int(value[1], 16), before, after

    period, _, _ = read('xp/1wx', 0xfed00004)
    boot, _, _ = read('x/1gx', anchor)
    if not (0 < period <= 100_000_000 and boot > 0):
        raise ValueError('Unexpected HPET period or boot anchor for the owned guest')
    # QEMU may read MMIO a word at a time. Use the same rollover guard as
    # the guest, and bracket the low word read with the host clock.
    for _ in range(3):
        high, _, _ = read('xp/1wx', 0xfed000f4)
        low, before, after = read('xp/1wx', 0xfed000f0)
        again, _, _ = read('xp/1wx', 0xfed000f4)
        if high == again:
            ns = ((high << 32) | low) * period // 1_000_000 - boot
            if ns > 0:
                return {'guest_ns': ns, 'before_ns': before, 'after_ns': after}
            break
    raise ValueError('Could not read the owned guest HPET counter')


def sample_bounds(window):
    before, after = (window[key] for key in ('before', 'after'))
    start, end = window['start_monotonic_ns'], window['end_monotonic_ns']
    if not (start <= before['before_ns'] <= before['after_ns'] < after['before_ns'] <= after['after_ns'] <= end and
            0 < before['guest_ns'] < after['guest_ns']):
        raise ValueError('Guest clock reads must lie inside the Minecraft sample')
    guest_elapsed = after['guest_ns'] - before['guest_ns']
    if (before['after_ns'] - start > 100_000_000 or end - after['before_ns'] > 100_000_000 or
            abs(guest_elapsed - (after['before_ns'] - before['before_ns'])) > 100_000_000):
        raise ValueError('Minecraft and host sample clocks could not be aligned')
    return before['guest_ns'], after['guest_ns']


def summarize(run, measurement, *, target_fps=None):
    frame_times = run / Path(LEDGER).name
    if not frame_times.is_file():
        raise ValueError('No Minecraft frame ledger on the stopped guest disk')
    with frame_times.open('rb') as stream:
        raw = stream.read(MAX_BYTES + 1)
    if not HEADER.size < len(raw) <= MAX_BYTES:
        raise ValueError('Truncated or oversized Minecraft frame ledger')
    magic, pid, count, incomplete = HEADER.unpack_from(raw)
    pids = re.findall(r'^MINECRAFT_CLIENT17_START version=1\.20\.4 platform=wayland demo=true pid=(\d+)$',
                      (run / 'desktop-client.log').read_text(errors='replace'), re.M)
    if (magic != MAGIC or incomplete or pids != [str(pid)] or
            len(raw) != HEADER.size + count * FRAME.size):
        raise ValueError('Incomplete or unrelated Minecraft frame ledger')

    if not measurement.get('complete_scene_samples', measurement['eligible']) or \
            'frame_time_clock_error' in measurement:
        raise ValueError('Frame ledger requires a complete scene sample and a measured clock window')
    start, end = sample_bounds(measurement['frame_time_window'])
    rows = list(FRAME.iter_unpack(raw[HEADER.size:]))
    result = summarize_intervals(rows, start, end, target_fps=target_fps)
    result.update(performance_eligible=measurement['eligible'], client_pid=pid,
                  ledger_sha256=hashlib.sha256(raw).hexdigest(), total_frames=count)
    return result


def counts_per_second(stamps, first, seconds):
    # A completion on a boundary belongs to the preceding second.
    edges = [bisect_right(stamps, first + i * 1_000_000_000) for i in range(seconds + 1)]
    return [right - left for left, right in zip(edges, edges[1:])]


def summarize_intervals(rows, start, end, *, target_fps=None):
    """Analyze the chart data after the caller has validated its own ledger format."""
    if not rows or rows[0][0] > start or rows[-1][0] < end or any(a[0] >= b[0] for a, b in zip(rows, rows[1:])):
        raise ValueError('Minecraft ledger does not span the sample with an increasing clock')
    # Minecraft measures a frame before calling its chart. Include a duration
    # only when that call and the preceding two calls are within the window.
    # The earlier hook bounds the game's actual interval start even if the
    # render thread was preempted before calling the chart.
    selected = [(previous, stamp, duration)
                for (earlier, _), (previous, _), (stamp, duration) in zip(rows, rows[1:], rows[2:])
                if start <= earlier and stamp <= end]
    if not selected or any(duration <= 0 for _, _, duration in selected):
        raise ValueError('Minecraft sample has missing or invalid frame durations')
    window_ns = end - start
    covered_ns = selected[-1][1] - selected[0][0]
    total_ns = sum(duration for _, _, duration in selected)
    if covered_ns < .95 * window_ns or abs(covered_ns - total_ns) > .01 * window_ns:
        raise ValueError('Minecraft frame durations do not cover the expected time window')
    durations = sorted(duration / 1_000_000 for _, _, duration in selected)
    result = {'source': 'Minecraft 1.20.4 F3 chart frame durations',
            'sampled_intervals': len(durations), 'guest_sample_bounds_ns': [start, end],
            'sample_window_ms': window_ns / 1_000_000, 'sampled_frame_time_ms': total_ns / 1_000_000,
            'sample_window_coverage_percent': 100 * covered_ns / window_ns,
            'median_ms': statistics.median(durations),
            'p95_ms': durations[math.ceil(.95 * len(durations)) - 1],
            'p99_ms': durations[math.ceil(.99 * len(durations)) - 1], 'max_ms': durations[-1],
            'over_50_ms': sum(duration > 50 for duration in durations),
            'over_100_ms': sum(duration > 100 for duration in durations)}
    if target_fps is not None:
        if type(target_fps) is not int or target_fps <= 0:
            raise ValueError('Expected a positive integer for the target frame rate')
        second_ns = 1_000_000_000
        first = selected[0][0]
        # Count frame completions inside each full second of ledger coverage.
        ends = [stamp for _, stamp, _ in selected]
        per_second = counts_per_second(ends, first, covered_ns // second_ns)
        result['target_cadence'] = {
            'fps': target_fps,
            'first_second_guest_ns': first,
            'frames_per_full_second': per_second,
            'full_seconds_meeting_target': sum(fps >= target_fps for fps in per_second),
            'frames_within_budget': sum(duration * target_fps <= second_ns for _, _, duration in selected),
        }
    return result


if __name__ == '__main__':
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path)
    parser.add_argument('--target-fps', type=int)
    parser.add_argument('--measurement', type=Path,
                        help='measurement JSON to use instead of measurement.json')
    arguments = parser.parse_args()
    run = arguments.run
    try:
        measurement = arguments.measurement or (run / 'measurement.json')
        print(json.dumps(summarize(run, json.loads(measurement.read_text()),
                                   target_fps=arguments.target_fps), indent=2))
    except (OSError, ValueError) as error:
        parser.exit(1, f'{error}\n')
