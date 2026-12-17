#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Match VirGL desktop presents to timestamped QEMU 10.2 control-queue events."""

import argparse
from bisect import bisect_left
from collections import Counter
import csv
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
import hashlib
import json
import math
from pathlib import Path
import re
import statistics


DRAW, SET, FLUSH = 0x207, 0x103, 0x104
ATTACH, DETACH = 0x202, 0x203
COMMAND = re.compile(r'virtio_gpu_cmd_(ctx_submit|ctx_res_attach|ctx_res_detach|set_scanout|res_flush) (.*)')
COMMANDS = {'ctx_submit': DRAW, 'ctx_res_attach': ATTACH, 'ctx_res_detach': DETACH,
            'set_scanout': SET, 'res_flush': FLUSH}
CREATE = re.compile(r'virtio_gpu_fence_ctrl fence (0x[0-9a-f]+), type (0x[0-9a-f]+)')
REPLY = re.compile(r'virtio_gpu_fence_resp fence (0x[0-9a-f]+)')
OUTPUT = re.compile(r'^VIRGL_OUTPUT pixels=(\d+) regions=\d+ draw_us=(\d+) set_us=(\d+) '
                    r'flush_us=(\d+) fence=(\d+) sleeps=\d+ sleep_us=\d+$', re.M)
DRAW_DETAIL = re.compile(r'ctx (0x[0-9a-f]+), size \d+')
SET_DETAIL = re.compile(r'id (\d+), (res 0x[0-9a-f]+, w \d+, h \d+, x \d+, y \d+)')
FLUSH_DETAIL = re.compile(r'res (0x[0-9a-f]+), w (\d+), h (\d+), x (\d+), y (\d+)')
EPOCH = datetime(1970, 1, 1, tzinfo=timezone.utc)
MICROSECOND = timedelta(microseconds=1)
SDL_HEADER = re.compile(r'SDL_TIMING_V1 pid=(\d+) attempted=(\d+)')
SDL_FIELDS = ['phase', 'realtime_ns', 'duration_ns', 'argument', 'result']


@dataclass
class Fence:
    command: int
    start: datetime | None
    args: str
    enqueued: datetime
    reply: datetime | None = None


def host_fences(trace):
    fences = {}
    pending = None
    for line in trace.splitlines():
        time, _, event = line.partition(' ')
        if not event.startswith(('virtio_gpu_cmd_', 'virtio_gpu_fence_')):
            continue
        when = datetime.fromisoformat(time)
        if match := COMMAND.fullmatch(event):
            name, detail = match.groups()
            pending = COMMANDS[name], when, detail
        elif match := CREATE.fullmatch(event):
            fence, command = (int(value, 16) for value in match.groups())
            if fence in fences:
                raise ValueError(f'Duplicate host fence {fence}; use a trace from one device generation')
            start, args = (pending[1], pending[2]) if pending and pending[0] == command else (None, '')
            fences[fence] = Fence(command, start, args, when)
            pending = None
        elif match := REPLY.fullmatch(event):
            fence = int(match[1], 16)
            if fence in fences:
                if fences[fence].reply is not None:
                    raise ValueError(f'Duplicate reply for host fence {fence}')
                fences[fence].reply = when
    return fences


def scanout_sample(fences, draw_id):
    draw, set_scanout, flush = (fences.get(draw_id + offset) for offset in range(3))
    if not all(row and row.start and row.reply for row in (draw, set_scanout, flush)):
        return None, 'missing_host_events'
    if (draw.command, set_scanout.command, flush.command) != (DRAW, SET, FLUSH):
        return None, 'other_fence_sequence'
    context, binding, area = (DRAW_DETAIL.fullmatch(draw.args), SET_DETAIL.fullmatch(set_scanout.args),
                              FLUSH_DETAIL.fullmatch(flush.args))
    if (not context or int(context[1], 16) != 2 or not binding or binding[1] != '0' or not area or
            not int(area[1], 16) or binding[2] != flush.args):
        return None, 'different_context_or_scanout'
    # QEMU can publish a pair of replies together when the commands are queued
    # as a group. Validate execution order independently of replies.
    if not (draw.start <= draw.enqueued <= draw.reply <= set_scanout.start <= set_scanout.enqueued <= flush.start
            <= flush.enqueued <= flush.reply and set_scanout.enqueued <= set_scanout.reply):
        return None, 'inconsistent_host_timestamps'
    return {
        'draw_fence': draw_id, 'scanout_resource': int(area[1], 16), 'flush_size': f'{area[2]}x{area[3]}',
        'host_draw_handler_us': us(draw.start, draw.enqueued),
        'host_draw_fence_us': us(draw.enqueued, draw.reply),
        'draw_reply_to_set_entry_us': us(draw.reply, set_scanout.start),
        'host_set_handler_us': us(set_scanout.start, set_scanout.enqueued),
        'host_set_fence_us': us(set_scanout.enqueued, set_scanout.reply),
        'set_entry_to_flush_entry_us': us(set_scanout.start, flush.start),
        'set_reply_to_flush_entry_us': us(set_scanout.reply, flush.start),
        'host_flush_handler_us': us(flush.start, flush.enqueued),
        'host_flush_fence_us': us(flush.enqueued, flush.reply),
        'set_entry_to_flush_reply_us': us(set_scanout.start, flush.reply),
    }, None


def us(start, end):
    return (end - start) // MICROSECOND


def output_samples(guest, fences):
    matches = []
    unmatched = Counter()
    seen = set()
    for output in OUTPUT.finditer(guest):
        pixels, draw_us, set_us, flush_us, draw_id = (int(value) for value in output.groups())
        if draw_id in seen:
            raise ValueError(f'Duplicate guest draw fence {draw_id}')
        seen.add(draw_id)
        row, error = scanout_sample(fences, draw_id)
        if error:
            unmatched[error] += 1
            continue
        row.update(gpu_copy_pixels=pixels, guest_draw_us=draw_us, guest_set_us=set_us,
                   guest_flush_us=flush_us, guest_set_through_flush_us=set_us + flush_us)
        matches.append(row)
    return matches, unmatched


def stats(values):
    values = sorted(values)
    return {'median': statistics.median(values), 'p95': values[math.ceil(.95 * len(values)) - 1]}


def unix_ns(when):
    delta = when - EPOCH
    return ((delta.days * 86400 + delta.seconds) * 1_000_000 + delta.microseconds) * 1000


@dataclass(order=True)
class SdlCall:
    start: int
    duration: int
    phase: str
    argument: int
    result: int


def sdl_samples(path, pid, rows, fences):
    content = path.read_bytes()
    lines = iter(content.decode('ascii').splitlines())
    header = SDL_HEADER.fullmatch(next(lines, ''))
    if not header or pid <= 0 or int(header[1]) != pid:
        raise ValueError('SDL probe PID must match the recorded QEMU process')
    reader = csv.DictReader(lines)
    if reader.fieldnames != SDL_FIELDS:
        raise ValueError('Unexpected SDL probe CSV columns')
    calls = sorted(SdlCall(int(c['realtime_ns']), int(c['duration_ns']), c['phase'], int(c['argument']),
                           int(c['result'])) for c in reader)
    attempted = int(header[2])
    if (not calls or attempted < len(calls) or any(c.start <= 0 or c.duration < 0 or
            c.phase not in ('make_current', 'swap_window', 'set_swap_interval') for c in calls)):
        raise ValueError('Missing or invalid SDL probe calls')
    starts = [c.start for c in calls]
    totals = Counter(c.phase for c in calls)
    interval = Counter((c.argument, c.result) for c in calls if c.phase == 'set_swap_interval')
    skipped = Counter()
    matches = []
    for row in rows:
        flush = fences[row['draw_fence'] + 2]
        low, high = unix_ns(flush.start), unix_ns(flush.enqueued)
        if attempted > len(calls) and high > starts[-1]:
            skipped['past_retained_sdl_calls'] += 1
            continue
        # QEMU emits UTC with microsecond precision and the probe measures an
        # elapsed monotonic duration. Allow for the trace timestamp truncation.
        window = calls[bisect_left(starts, low):bisect_left(starts, high + 1000)]
        if (high <= low or not window or window[-1].phase != 'swap_window' or
                not window[:-1] or any(c.phase != 'make_current' or c.result != 0 for c in window[:-1]) or
                any(a.start + a.duration > b.start for a, b in zip(window, window[1:])) or
                window[-1].start + window[-1].duration > high + 999):
            skipped['incomplete_or_unexpected_sdl_calls'] += 1
            continue
        handler = high - low
        swap = window[-1].duration
        make = sum(c.duration for c in window[:-1])
        matches.append({'host_flush_handler_us': handler / 1000, 'swap_window_us': swap / 1000,
                        'make_current_us': make / 1000, 'other_handler_us': (handler - swap - make) / 1000,
                        'swap_share_percent': 100 * swap / handler})
    if not matches:
        raise ValueError('No SDL display calls matched a completed scanout flush')
    return {'probe_sha256': hashlib.sha256(content).hexdigest(), 'qemu_pid': pid, 'calls_attempted': attempted,
            'calls_retained': len(calls), 'calls_unrecorded': attempted - len(calls), 'retained_by_phase': dict(totals),
            'swap_interval_requests': [{'interval': key[0], 'result': key[1], 'calls': value}
                                       for key, value in sorted(interval.items())],
            'matched_flushes': len(matches), 'unmatched_flushes': dict(skipped),
            'timing': {key: stats(row[key] for row in matches) for key in matches[0]},
            'scope': ('Time spent in the host SDL calls, including any waiting in the driver. '
                      'This does not measure vblank or independently time GPU work.')}


def summarize(guest_path, trace_path, sdl_path=None, qemu_pid=None):
    guest_bytes, trace_bytes = guest_path.read_bytes(), trace_path.read_bytes()
    guest = guest_bytes.decode(errors='replace')
    fences = host_fences(trace_bytes.decode())
    rows, unmatched = output_samples(guest, fences)
    if not rows:
        raise ValueError('No guest presents matched; canonical QEMU trace must include timestamped entries and fences')
    summary = {'scope': 'all retained completed presents, including startup; not a game FPS measurement',
               'guest_log_sha256': hashlib.sha256(guest_bytes).hexdigest(),
               'guest_log_bytes': len(guest_bytes), 'guest_log_limit_reached': 'GRAPHICS_LOG_LIMIT ' in guest,
               'host_trace_sha256': hashlib.sha256(trace_bytes).hexdigest(), 'host_fences': len(fences),
               'matched': len(rows), 'unmatched': dict(unmatched),
               'scanout_resources': dict(Counter(row['scanout_resource'] for row in rows)),
               'flush_sizes': dict(Counter(row['flush_size'] for row in rows)),
               'full_gpu_copy': sum(row['gpu_copy_pixels'] == 1280 * 768 for row in rows),
               'timing_us': {key: stats(row[key] for row in rows) for key in rows[0] if key.endswith('_us')},
               'attribution': ('Host callback and fence durations use only the QEMU clock. The interval from a host '
                               'reply to the next handler includes guest wakeup, submission and host dispatch. '
                               'A negative value means the next command began before the first reply.')}
    if sdl_path is not None:
        summary['sdl'] = sdl_samples(sdl_path, qemu_pid, rows, fences)
    return summary


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('guest_log', type=Path)
    parser.add_argument('host_trace', type=Path)
    parser.add_argument('--sdl-timing', type=Path)
    parser.add_argument('--qemu-pid', type=int, help='QEMU PID recorded by the runner')
    args = parser.parse_args()
    if (args.sdl_timing is None) != (args.qemu_pid is None):
        parser.error('--sdl-timing and --qemu-pid must be supplied together')
    print(json.dumps(summarize(args.guest_log, args.host_trace, args.sdl_timing, args.qemu_pid), indent=2))
