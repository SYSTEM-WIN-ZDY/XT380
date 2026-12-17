# SPDX-License-Identifier: Apache-2.0
"""Measure the work and waits between Minecraft's matched VirGL submissions."""
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
from dataclasses import dataclass, replace
from pathlib import Path
import hashlib
import json
import statistics
import struct
import sys

from attribute_submit_gaps import HEADER, MS, NS, align, anchors_for_threads, get, guest_phases, metric_ms, read_guest, read_host

SPAN_V1 = struct.Struct("<QQQQQIIii")
SPAN = struct.Struct("<QQQQQQQIIii")
EXEC, DRM, WAYLAND_DISPATCH, WAYLAND_ROUNDTRIP, POLL = range(1, 6)


@dataclass(frozen=True)
class Span:
    start: int
    end: int
    cpu_start: int
    cpu_end: int
    detail: int
    tid: int
    phase: int
    result: int
    error: int
    start_tsc: int = 0
    end_tsc: int = 0


def tsc_clock(points):
    points.sort()
    width = min(32, len(points) // 2)
    assert width >= 2
    leading = points[width // 2]
    trailing = points[-width + width // 2]
    elapsed_ns = trailing[1] - leading[1]
    elapsed_ticks = trailing[0] - leading[0]
    assert elapsed_ns > 0 and elapsed_ticks > 0

    def decode(ticks):
        return leading[1] + (ticks - leading[0]) * elapsed_ns // elapsed_ticks

    # A vCPU can be rescheduled between clock_gettime and RDTSC. Use the
    # median skew to calibrate the offset, and retain the observed clock error.
    adjustment = int(statistics.median([stamp - decode(ticks) for ticks, stamp in points]))
    errors = [abs(stamp - decode(ticks) - adjustment) for ticks, stamp in points]
    assert metric_ms(errors)["p95_ms"] < 2.0, "guest TSC and monotonic time diverged"
    return (lambda ticks: decode(ticks) + adjustment), {
        "anchors": len(points),
        "tsc_khz": round(elapsed_ticks * MS / elapsed_ns, 3),
        "absolute_anchor_error_ms": metric_ms(errors),
    }


def read_spans(path):
    data = path.read_bytes()
    magic, count, dropped, pid, width = HEADER.unpack_from(data)
    assert (magic, width) in ((b"XJ3VREN1", SPAN_V1.size), (b"XJ3VREN2", SPAN.size)) and count > 0
    assert len(data) == HEADER.size + count * width
    clocks = {}
    if magic == b"XJ3VREN1":
        spans = [Span(*row) for row in SPAN_V1.iter_unpack(data[HEADER.size:])]
    else:
        raw = [Span(*row[:5], *row[7:], *row[5:7]) for row in SPAN.iter_unpack(data[HEADER.size:])]
        anchors = defaultdict(list)
        for span in raw:
            if span.phase == EXEC:
                anchors[span.tid].extend(((span.start_tsc, span.start), (span.end_tsc, span.end)))
        decoders = {}
        for tid, points in anchors.items():
            if len(points) >= 4:
                decoders[tid], clocks[tid] = tsc_clock(points)
        spans = []
        for span in raw:
            if span.phase != EXEC:
                if span.tid not in decoders:
                    continue
                convert = decoders[span.tid]
                span = replace(span, start=convert(span.start_tsc), end=convert(span.end_tsc))
            spans.append(span)
    assert all(0 < s.start <= s.end and s.tid > 0 and EXEC <= s.phase <= POLL for s in spans)
    return pid, dropped, spans, clocks


def link_execs(guest, spans):
    execs = sorted((s for s in spans if s.phase == EXEC and s.result == 0), key=lambda s: s.start)
    assert len(execs) == len(guest), ("exec trace counts differ", len(execs), len(guest))
    for g, s in zip(guest, execs, strict=True):
        # Both clocks are read in the same invocation, with the older tracer
        # entering first and returning its timestamp before the detail probe.
        assert g.start <= s.start <= g.end <= s.end, (g, s)
    return execs


def covered(intervals):
    total = 0
    covered_until = 0
    for lo, hi in sorted(intervals):
        start = max(lo, covered_until)
        if hi > start:
            total += hi - start
            covered_until = hi
    return total


def phases(start, end, spans):
    wayland, drm, poll = [], [], []
    observed = Counter()
    for span in spans:
        lo, hi = max(start, span.start), min(end, span.end)
        if lo >= hi:
            continue
        if span.phase in (WAYLAND_DISPATCH, WAYLAND_ROUNDTRIP):
            wayland.append((lo, hi))
        elif span.phase in (EXEC, DRM):
            drm.append((lo, hi))
            observed[f"0x{span.detail:x}"] += 1
        elif span.phase == POLL:
            poll.append((lo, hi))
    # The Wayland library also calls ppoll. Count overlapping calls once.
    inside_wayland = covered(wayland)
    with_drm = covered(wayland + drm)
    all_known = covered(wayland + drm + poll)
    return inside_wayland, with_drm - inside_wayland, all_known - with_drm, end - start - all_known, observed


def gap_rows(matched, execs, spans, receipts, start, shift):
    by_start = sorted(spans, key=lambda span: span.start)
    # Deeper poll spans can end first. Use the prefix end for an overlap search.
    prefix_end = []
    for span in by_start:
        prefix_end.append(max(span.end, prefix_end[-1] if prefix_end else 0))
    rows = []
    for before, after in zip(matched, matched[1:]):
        left, _, previous = before
        right, _, next_ = after
        if right != left + 1:
            continue
        a, b = execs[left], execs[right]
        if a.end >= b.start:
            continue
        wall = b.start - a.end
        delta = b.cpu_start - a.cpu_end
        scheduled = min(wall, max(delta, 0)) if a.cpu_end > 0 and -MS <= delta <= wall + MS else None
        overlap = []
        for index in range(bisect_right(prefix_end, a.end), len(by_start)):
            span = by_start[index]
            if span.start >= b.start:
                break
            if span.end > a.end:
                overlap.append(span)
        wl, drm, poll, other, requests = phases(a.end, b.start, overlap)
        host_a, host_b = a.end + shift, b.start + shift
        rows.append({
            "window_offset_s": round((host_a - start) / NS, 6),
            "guest_start_ns": a.end,
            "guest_end_ns": b.start,
            "wall_ns": wall,
            "scheduled_cpu_ns": scheduled,
            "outside_scheduled_cpu_ns": wall - scheduled if scheduled is not None else None,
            "wayland_dispatch_ns": wl,
            "other_drm_ioctl_ns": drm,
            "poll_outside_recorded_wayland_or_drm_ns": poll,
            "outside_recorded_calls_ns": other,
            "other_drm_requests": dict(requests),
            "before_fence": previous.fence_id,
            "after_fence": next_.fence_id,
            "before_bytes": previous.size,
            "after_bytes": next_.size,
            "capture_replies_in_gap": bisect_right(receipts, host_b) - bisect_right(receipts, host_a),
        })
    return rows


def capture_intervals(receipts, start, shift, spans, gaps):
    order = sorted(zip(receipts, receipts[1:]), key=lambda pair: pair[1] - pair[0], reverse=True)
    windows = []
    for host_a, host_b in order[:8]:
        a, b = host_a - shift, host_b - shift
        calls = covered([(max(a, s.start), min(b, s.end)) for s in spans if s.phase == EXEC])
        wl, drm, poll, _, _ = phases(a, b, [s for s in spans if s.phase != EXEC])
        intervals = [(max(row["guest_start_ns"], a), min(row["guest_end_ns"], b)) for row in gaps]
        longest_gap = max((hi - lo for lo, hi in intervals if lo < hi), default=0)
        windows.append({
            "offset_s": round((host_a - start) / NS, 6),
            "wall_ms": round((b - a) / MS, 3),
            "exec_ioctl_ms": round(calls / MS, 3),
            "wayland_dispatch_ms": round(wl / MS, 3),
            "other_drm_ioctl_ms": round(drm / MS, 3),
            "poll_outside_known_waits_ms": round(poll / MS, 3),
            "longest_inter_exec_overlap_ms": round(longest_gap / MS, 3),
        })
    return windows


def slow_returns(matched, execs, captures, start, shift):
    receipts = [capture["copy_reply_ns"] for capture in captures]
    ordered = sorted(matched, key=lambda row: row[1].end + shift - row[2].reply, reverse=True)
    rows = []
    for index, guest, host in ordered[:8]:
        span = execs[index]
        returned = guest.end + shift
        following = bisect_right(receipts, host.reply)
        capture = captures[following] if following < len(captures) and receipts[following] < returned else None
        row = {
            "fence": host.fence_id,
            "bytes": host.size,
            "reply_offset_s": round((host.reply - start) / NS, 6),
            "host_reply_ns": host.reply,
            "java_return_on_host_clock_ns": returned,
            "ioctl_wall_ms": round((guest.end - guest.start) / MS, 3),
            "ioctl_scheduled_cpu_ms": round((span.cpu_end - span.cpu_start) / MS, 3),
            "host_submit_to_reply_ms": round((host.reply - host.start) / MS, 3),
            "reply_to_java_return_ms": round((returned - host.reply) / MS, 3),
        }
        if capture:
            row["next_capture_while_ioctl_pending"] = {
                "attach_after_reply_ms": round((capture["attach_request_ns"] - host.reply) / MS, 3),
                "completed_after_reply_ms": round((capture["copy_reply_ns"] - host.reply) / MS, 3),
                "fence": int(capture["copy_fence_id"], 0),
            }
        rows.append(row)
    return rows


def host_scheduling(path, start, windows):
    if not path.is_file():
        return None
    samples = [json.loads(line) for line in path.read_text().splitlines()]
    ticks = [row[0] for row in samples]
    assert ticks == sorted(ticks) and all(len(row) == 6 for row in samples)
    observations = []
    for phase, fence, a, b in windows:
        first = bisect_left(ticks, a)
        last = bisect_right(ticks, b) - 1
        if first >= last:
            continue
        previous, current = samples[first], samples[last]
        times = [[(right[index] - left[index]) / MS for index in (0, 1)]
                 for left, right in zip(previous[2:], current[2:], strict=True)]
        assert all(scheduled >= 0 and queued >= 0 for scheduled, queued in times)
        observations.append({
            "phase": phase,
            "fence": fence,
            "guest_interval_ms": round((b - a) / MS, 3),
            "measurement_offset_s": round((previous[0] - start) / NS, 6),
            "covered_ms": round((current[0] - previous[0]) / MS, 3),
            "largest_sample_interval_ms": round(max(ticks[i + 1] - ticks[i] for i in range(first, last)) / MS, 3),
            "vcpu_scheduled_ms": [round(scheduled, 3) for scheduled, _ in times],
            "vcpu_runqueue_delay_ms": [round(queued, 3) for _, queued in times],
        })
    return {
        "samples": len(samples),
        "counter_nonzero_runqueue_samples": sum(any(t[1] for t in row[2:]) for row in samples),
        "windows_with_inner_samples": observations,
        "raw_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
    }


def summarize(work):
    observed = get(work / "world-and-performance.json")
    measurement, trace = observed["measurement"], observed["trace"]
    start, end = (measurement[key] for key in ("start_ns", "end_ns"))
    assert measurement["eligible"] and 59.99 <= trace["window_seconds"] <= 60.01
    context, = trace["window_source_contexts"]
    host = read_host(work / "virtio-resource.trace", context)
    pid, guest = read_guest(work / "virgl-submit.bin")
    render_pid, dropped, spans, clocks = read_spans(work / "render-thread.bin")
    assert pid == render_pid and dropped == 0, (pid, render_pid, dropped)
    tid, anchors = anchors_for_threads(guest, host)
    matched, fits = align(guest[tid], host, anchors, start, end)
    packets = sum(start <= q.start and q.reply < end for q in host)
    assert len(matched) >= 0.95 * packets and packets > 0
    ordering = guest_phases(matched)
    shift = ordering["offset_used_ns"] if ordering else fits[len(fits) // 2]["offset_ns"]
    thread = [span for span in spans if span.tid == tid]
    execs = link_execs(guest[tid], thread)
    receipts = [capture["copy_reply_ns"] for capture in trace["snapshots"]]
    rows = gap_rows(matched, execs, thread, receipts, start, shift)
    longest = sorted(rows, key=lambda gap: gap["wall_ns"], reverse=True)
    returns = slow_returns(matched, execs, trace["snapshots"], start, shift)
    host_windows = [("reply_to_java_return", row["fence"], row["host_reply_ns"], row["java_return_on_host_clock_ns"])
                    for row in returns]
    host_windows.extend(("between_execs", row["before_fence"], row["guest_start_ns"] + shift,
                         row["guest_end_ns"] + shift) for row in longest[:12])
    late = [row for row in rows if row["wall_ns"] >= 30 * MS]
    assert rows and sum(row["scheduled_cpu_ns"] is not None for row in rows) >= 0.98 * len(rows)
    measures = ("wall_ns", "scheduled_cpu_ns", "outside_scheduled_cpu_ns", "wayland_dispatch_ns", "other_drm_ioctl_ns",
                "poll_outside_recorded_wayland_or_drm_ns", "outside_recorded_calls_ns")
    return {
        "context": context,
        "render_tid": tid,
        "guest_pid": pid,
        "host_execs_in_sample": packets,
        "matched_execs_in_sample": len(matched),
        "thread_spans": len(thread),
        "dropped_spans": dropped,
        "wait_clock": clocks.get(tid),
        "clock_alignment": "shared offset" if ordering else "sample midpoint offset",
        "scene": measurement["samples"][0]["coords"],
        "f3": measurement["f3_summary"],
        "all_gap_ms": {key.removesuffix("_ns"): metric_ms([row[key] for row in rows if row[key] is not None])
                       for key in measures},
        "gaps_of_at_least_30_ms": len(late),
        "late_gap_ms": {key.removesuffix("_ns"): metric_ms([row[key] for row in late if row[key] is not None])
                        for key in measures},
        "longest_gaps": longest[:12],
        "longest_reply_to_java_return": returns,
        "longest_capture_intervals": capture_intervals(receipts, start, shift, thread, rows),
        "host_vcpu_scheduling": host_scheduling(work / "host-vcpu-timeline.jsonl", start, host_windows),
        "raw_render_timeline_sha256": hashlib.sha256((work / "render-thread.bin").read_bytes()).hexdigest(),
    }


if __name__ == "__main__":
    work = Path(sys.argv[1]).resolve()
    report = summarize(work)
    (work / "render-thread-attribution.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({key: value for key, value in report.items() if key != "longest_gaps"}, indent=2))
