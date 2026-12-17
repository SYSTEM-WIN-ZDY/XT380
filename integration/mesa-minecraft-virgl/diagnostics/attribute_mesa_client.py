# SPDX-License-Identifier: Apache-2.0
"""Join Mesa's Wayland swap timing to the service's sync replies."""

from bisect import bisect_left, bisect_right
from collections import defaultdict
from dataclasses import dataclass
import hashlib
import struct

from attribute_minecraft_scanout import coverage_ns
from attribute_render_thread import DRM, EXEC, POLL, WAYLAND_DISPATCH, WAYLAND_ROUNDTRIP, link_execs, read_spans
from attribute_submit_gaps import HEADER, MS, metric_ms
from wayland_frame_trial import CLIENT_MAGIC


RECORD = struct.Struct('<Q6I')
BEGIN, FLUSH, THROTTLE, BUFFER, COMMIT, REQUEST, END, DONE = range(1, 9)
TIMELINE = [BEGIN, FLUSH, THROTTLE, BUFFER, COMMIT, REQUEST, END]


@dataclass(frozen=True)
class Event:
    ns: int
    tid: int
    kind: int
    surface: int
    callback: int
    value: int
    reserved: int


def read_events(raw, pid):
    if len(raw) < HEADER.size:
        raise ValueError('Truncated Mesa client ledger')
    magic, count, dropped, owner, width = HEADER.unpack_from(raw)
    if (magic != CLIENT_MAGIC or width != RECORD.size or not 0 < count <= 131072 or dropped or owner != pid or
            len(raw) != HEADER.size + count * width):
        raise ValueError('Invalid, overflowing or unrelated Mesa client ledger')
    events = [Event(*row) for row in RECORD.iter_unpack(raw[HEADER.size:])]
    last = defaultdict(int)
    for event in events:
        if (not event.ns or not event.tid or not event.surface or event.reserved or
                not BEGIN <= event.kind <= DONE or event.ns < last[event.tid] or
                (event.kind in (REQUEST, DONE)) != bool(event.callback) or
                (event.kind == DONE and not event.value)):
            raise ValueError('Invalid Mesa event or thread timestamps')
        last[event.tid] = event.ns
    return events


def read_swaps(events, surface, tid):
    active = {}
    pending = {}
    replies = {}
    for event in sorted(events, key=lambda row: row.ns):
        if event.surface != surface:
            continue
        if event.kind == DONE:
            if event.callback not in pending or (event.callback, event.value) in replies:
                raise ValueError('Unpaired or repeated Mesa sync callback')
            replies[event.callback, event.value] = pending.pop(event.callback), event
            continue
        if event.tid != tid:
            raise ValueError('Mesa swap ran on a thread other than the matched Java render thread')
        if event.kind == BEGIN:
            if active:
                raise ValueError('Overlapping Mesa swaps on the selected surface')
            active = {BEGIN: event}
        elif not active or event.kind in active or event.kind <= next(reversed(active)):
            raise ValueError('Incomplete or unordered Mesa swap events')
        else:
            active[event.kind] = event
            if event.kind == REQUEST:
                if event.callback in pending:
                    raise ValueError('Mesa reused an outstanding callback ID')
                pending[event.callback] = active
            if event.kind == END:
                if event.value == 1 and active[BEGIN].value == 0 and list(active) != TIMELINE:
                    raise ValueError('Incomplete Mesa swap with VSync disabled')
                active = {}
    if active:
        raise ValueError('Mesa client exited during a swap')
    return replies


def call_coverage(spans, start, end, **groups):
    if end <= start:
        return {name: 0.0 for name in groups}
    return {name: coverage_ns(((row.start, row.end) for row in spans if row.phase in phases), start, end) / MS
            for name, phases in groups.items()}


def correlate_client(client_path, render_path, pid, tid, surface, frames, sync, submits):
    raw = client_path.read_bytes()
    replies = read_swaps(read_events(raw, pid), surface, tid)
    render_pid, dropped, all_spans, clocks = read_spans(render_path)
    if render_pid != pid or dropped or tid not in clocks:
        raise ValueError('Wrong process, overflow or missing render-thread clock calibration')
    spans = sorted((row for row in all_spans if row.tid == tid), key=lambda row: row.start)
    link_execs(submits, spans)
    starts = [row.start for row in spans]
    prefix_end = []
    for row in spans:
        prefix_end.append(max(row.end, prefix_end[-1] if prefix_end else 0))

    by_frame = {}
    for frame in frames:
        matches = []
        for reply in sync.get(frame.sequence, ()):
            if not reply.serial:
                raise ValueError('Client timing requires server sync reply serials')
            match = replies.get((reply.callback, reply.serial))
            if match is None:
                continue
            swap, done = match
            if (list(swap) != TIMELINE or swap[BEGIN].value or swap[END].value != 1 or frame.callbacks or
                    swap[COMMIT].ns > frame.capture_start or swap[REQUEST].ns > reply.dispatch or
                    done.ns < swap[REQUEST].ns or
                    not reply.sent or done.ns < reply.enqueued):
                raise ValueError('Mesa swap or callback contradicts the Wayland frame timeline')
            matches.append((reply, swap, done))
        if len(matches) > 1:
            raise ValueError('More than one Mesa swap matched to the same published frame')
        if matches:
            by_frame[frame.sequence] = matches[0]

    ordered_frames = sorted(by_frame)
    serials = [by_frame[index][0].serial for index in ordered_frames]
    if any(left >= right for left, right in zip(serials, serials[1:])):
        raise ValueError('Mesa callback matched a non-monotonic server sync serial')

    gaps = {}
    values = defaultdict(list)
    for before, after in zip(frames, frames[1:]):
        pair = by_frame.get(before.sequence)
        following = by_frame.get(after.sequence)
        if pair is None or following is None:
            continue
        reply, swap, done = pair
        _, next_swap, _ = following
        if (not swap[END].ns <= next_swap[BEGIN].ns or
                not swap[REQUEST].ns <= done.ns <= next_swap[THROTTLE].ns):
            raise ValueError('Previous sync callback did not complete before the next swap advanced')
        start, stop = before.publish_end, after.capture_start
        # The service records sendmsg return from its own thread. Another
        # vCPU can handle the callback before that thread takes its timestamp.
        deltas = {
            'sync_enqueue_to_client_callback': done.ns - reply.enqueued,
            'server_send_return_to_client_callback': done.ns - reply.sent,
            'client_callback_to_next_commit': next_swap[COMMIT].ns - done.ns,
            'next_commit_to_capture': stop - next_swap[COMMIT].ns,
            'between_swaps': next_swap[BEGIN].ns - swap[END].ns,
            'next_swap_begin_to_client_callback': done.ns - next_swap[BEGIN].ns,
            'next_swap_drawable_flush': next_swap[FLUSH].ns - next_swap[BEGIN].ns,
            'next_swap_throttle': next_swap[THROTTLE].ns - next_swap[FLUSH].ns,
            'next_swap_prepare_buffer': next_swap[BUFFER].ns - next_swap[THROTTLE].ns,
            'next_swap_buffer_ready_to_commit': next_swap[COMMIT].ns - next_swap[BUFFER].ns,
        }
        for name, ns in deltas.items():
            values[name].append(ns)
        # Restrict the potentially overlapping calls to the same window and
        # keep their union so nested Wayland and DRM calls are counted once.
        overlapping = spans[bisect_right(prefix_end, start):bisect_left(starts, stop)]
        timings = call_coverage(overlapping, start, stop, submit=(EXEC,), other_drm=(DRM,),
                                wayland=(WAYLAND_DISPATCH, WAYLAND_ROUNDTRIP),
                                poll=(POLL,), union=(EXEC, DRM, WAYLAND_DISPATCH, WAYLAND_ROUNDTRIP, POLL))
        outside = (stop - start) / MS - timings['union']
        gaps[before.sequence] = {
            'callback_id': reply.callback, 'callback_serial': reply.serial, 'callback_tid': done.tid,
            **{f'{name}_ms': ns / MS for name, ns in deltas.items()},
            'before_next_capture_call_overlap_ms': timings,
            'before_next_capture_outside_observed_calls_ms': outside,
        }
    expected = len(frames) - 1
    if len(gaps) < .95 * expected:
        raise ValueError(f'Insufficient Mesa callback coverage: {len(gaps)}/{expected} frame gaps')
    return gaps, {
        'matching_publish_intervals': len(gaps), 'publish_intervals': expected,
        'matched_swaps': len(by_frame),
        'callback_threads': sorted({row['callback_tid'] for row in gaps.values()}),
        'callbacks_before_server_send_return_sample': sum(
            ns < 0 for ns in values['server_send_return_to_client_callback']),
        'callbacks_before_next_swap': sum(ns < 0 for ns in values['next_swap_begin_to_client_callback']),
        'ms': {name: metric_ms(samples) for name, samples in values.items()},
        'render_thread_clock': clocks[tid],
        'sha256': {client_path.name: hashlib.sha256(raw).hexdigest(),
                   render_path.name: hashlib.sha256(render_path.read_bytes()).hexdigest()},
    }
