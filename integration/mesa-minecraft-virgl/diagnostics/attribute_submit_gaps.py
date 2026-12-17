# SPDX-License-Identifier: Apache-2.0
"""Align native Wayland Minecraft's guest ioctl, host fence and JVM clocks."""
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path
import gzip
import hashlib
import json
import math
import re
import statistics
import struct
import sys

NS = 1_000_000_000
MS = 1_000_000
HOST_SLOP = 3 * MS
SIGNATURE_WIDTH = 8
FIVE_SECONDS = 5 * NS
LINE = re.compile(r"(\S+) (virtio_gpu_\w+) (.*)")
SUBMIT = re.compile(r"ctx (\S+), size (\d+)")
FENCE = re.compile(r"fence (\S+), type (\S+)")
REPLY = re.compile(r"fence (\S+)")
NUMBERS = re.compile(r"^\[\s*(\d+)(ms|ns)\s*\]\[\s*(\d+)(ms|ns)\s*\]\[\w+\s*\]\[([^]]+)\]\s+(.*)$")
SAFEPOINT = re.compile(r'^Safepoint "([^"]+)".*Total: (\d+) ns$')
INITIAL_HEAP = re.compile(r"^Heap Initial Capacity: (\d+)([KMG])$")
MAX_HEAP = re.compile(r"^Heap Max Capacity: (\d+)([KMG])$")
HEADER = struct.Struct("<8sIIII")
RECORD = struct.Struct("<QQQII")
RECORD_V2 = struct.Struct("<QQQ4I")


@dataclass(frozen=True)
class Guest:
    start: int
    end: int
    real: int
    size: int
    tid: int
    flags: int | None = None


@dataclass(frozen=True)
class Host:
    start: int
    fence: int
    reply: int
    size: int
    fence_id: int


def get(path):
    return json.loads(path.read_text())


def open_trace(path, mode):
    if not path.is_file() and path.suffix == ".trace":
        return gzip.open(path.with_suffix(".trace.gz"), mode)
    return path.open(mode)


def ns(utc):
    stamp = datetime.fromisoformat(utc)
    return int(stamp.timestamp()) * NS + stamp.microsecond * 1_000


def read_guest(path):
    raw = path.read_bytes()
    magic, count, dropped, pid, width = HEADER.unpack_from(raw)
    assert (magic, width) in ((b"XJ3VSUB1", RECORD.size), (b"XJ3VSUB2", RECORD_V2.size))
    assert pid > 0 and count > 0 and dropped == 0
    assert len(raw) == HEADER.size + count * width
    groups = defaultdict(list)
    layout = RECORD if magic == b"XJ3VSUB1" else RECORD_V2
    for row in layout.iter_unpack(raw[HEADER.size:]):
        if layout is RECORD_V2:
            assert row[-1] == 0
            row = row[:-1]
        record = Guest(*row)
        assert 0 < record.start <= record.end and record.real > 10**18 and record.size and record.tid
        groups[record.tid].append(record)
    for group in groups.values():
        group.sort(key=lambda record: record.start)
        assert all(a.end <= b.start for a, b in zip(group, group[1:]))
    return pid, groups


def read_host(path, context):
    pending = None
    in_flight = {}
    samples = []
    with open_trace(path, "rt") as stream:
        for line in stream:
            row = LINE.fullmatch(line.rstrip("\n"))
            if not row:
                continue
            time, event, args = row.groups()
            if event == "virtio_gpu_cmd_ctx_submit":
                name, size = SUBMIT.fullmatch(args).groups()
                assert pending is None
                pending = name, int(size), ns(time)
            elif event == "virtio_gpu_fence_ctrl" and pending is not None:
                key, kind = FENCE.fullmatch(args).groups()
                assert kind == "0x207"
                name, size, start = pending
                if name == context:
                    assert key not in in_flight
                    in_flight[key] = start, ns(time), size
                pending = None
            elif event == "virtio_gpu_fence_resp":
                key = REPLY.fullmatch(args)[1]
                record = in_flight.pop(key, None)
                if record:
                    start, fence, size = record
                    reply = ns(time)
                    assert start <= fence <= reply
                    samples.append(Host(start, fence, reply, size, int(key, 0)))
    return sorted(samples, key=lambda row: row.start)


def capacities_and_safepoints(path):
    capacities = {}
    safe = []
    gc_pauses = []
    line_count = 0
    for line in path.read_text().splitlines():
        row = NUMBERS.match(line)
        if not row:
            continue
        first, unit_first, second, unit_second, tags, message = (part.strip() for part in row.groups())
        assert {unit_first, unit_second} == {"ms", "ns"}
        stamp = int(first if unit_first == "ns" else second)
        line_count += 1
        if tags == "gc,init":
            for name, pattern in (("initial", INITIAL_HEAP), ("maximum", MAX_HEAP)):
                cap = pattern.fullmatch(message)
                if cap:
                    count, unit = cap.groups()
                    capacities[name] = int(count) * {"K": 1 << 10, "M": 1 << 20, "G": 1 << 30}[unit]
        elif tags == "safepoint":
            interval = SAFEPOINT.fullmatch(message)
            if interval:
                cause, duration = interval.groups()
                safe.append((stamp - int(duration), stamp, cause))
        elif tags == "gc":
            pause = re.search(r"^GC\(\d+\) Pause (.+) ([\d.]+)ms$", message)
            if pause:
                cause, millis = pause.groups()
                gc_pauses.append((stamp - round(float(millis) * MS), stamp, cause))
    assert capacities.keys() == {"initial", "maximum"} and safe, (path, line_count, capacities)
    return capacities, safe, gc_pauses


def unique_streaks(records):
    sizes = [row.size for row in records]
    unique = {}
    for index in range(len(sizes) - SIGNATURE_WIDTH + 1):
        sequence = tuple(sizes[index:index + SIGNATURE_WIDTH])
        unique[sequence] = -1 if sequence in unique else index
    return {key: index for key, index in unique.items() if index >= 0}


def anchors_for_threads(groups, host):
    host_sequences = unique_streaks(host)
    ranked = {}
    for tid, records in groups.items():
        intervals = {}
        for key, guest_index in unique_streaks(records).items():
            host_index = host_sequences.get(key)
            if host_index is None:
                continue
            for g, q in zip(records[guest_index:guest_index + SIGNATURE_WIDTH],
                            host[host_index:host_index + SIGNATURE_WIDTH], strict=True):
                assert g.size == q.size
                lo = q.reply - g.end
                hi = q.start - g.start
                if hi + HOST_SLOP >= lo and abs(q.start - g.real) < 10 * NS:
                    intervals[q.start] = (lo, hi)
        if intervals:
            ranked[tid] = sorted((time, x, y) for time, (x, y) in intervals.items())
    assert ranked, "no corroborating guest/host command streaks"
    tid = max(ranked, key=lambda key: len(ranked[key]))
    return tid, ranked[tid]


def overlap_peak(bounds, tolerance=HOST_SLOP):
    # Find the offset supported by the most event orderings. Timestamps that
    # differ by a few milliseconds are tolerated for this cross-clock match.
    edges = []
    for low, high in bounds:
        if low - tolerance <= high + tolerance:
            edges.append((low - tolerance, 1))
            edges.append((high + tolerance, -1))
    edges.sort(key=lambda row: (row[0], -row[1]))
    active = peak = 0
    candidates = []
    for index, (stamp, change) in enumerate(edges[:-1]):
        active += change
        next_stamp = edges[index + 1][0]
        if next_stamp <= stamp or active < peak:
            continue
        if active > peak:
            peak = active
            candidates = []
        candidates.append((next_stamp - stamp, (stamp + next_stamp) // 2))
    if not peak or not candidates:
        raise ValueError("no overlapping clock bounds")
    span, center = max(candidates)
    return center, peak, span


def align(guest, host, anchors, start, end):
    leading = [row.start for row in guest]
    clock_times = [time for time, _, _ in anchors]
    clock_fits = []
    matches = []
    seen = -1
    for center in range(start, end, FIVE_SECONDS):
        low = bisect_left(clock_times, center - 15 * NS)
        high = bisect_right(clock_times, center + 15 * NS)
        if high - low < 8:
            neighbors = sorted(anchors, key=lambda row: abs(row[0] - center))[:32]
        else:
            neighbors = anchors[low:high]
        offset, support, _ = overlap_peak([(a, b) for _, a, b in neighbors])
        clock_fits.append({"sample_offset_s": (center - start) / NS, "offset_ns": offset,
                           "anchors": len(neighbors), "support": support})
        for q in host:
            if not (center <= q.start < min(end, center + FIVE_SECONDS)) or q.reply >= end:
                continue
            j = bisect_right(leading, q.start - offset + HOST_SLOP) - 1
            candidates = []
            while j > seen and guest[j].end + offset >= q.reply - HOST_SLOP:
                g = guest[j]
                if g.size == q.size:
                    candidates.append(j)
                j -= 1
            if len(candidates) == 1:
                seen = candidates[0]
                matches.append((seen, guest[seen], q))
    return matches, clock_fits


def metric_ms(values):
    if not values:
        return None
    p95 = sorted(values)[math.ceil(len(values) * .95) - 1]
    return {"count": len(values), "sum_ms": round(sum(values) / MS, 3),
            "median_ms": round(statistics.median(values) / MS, 3),
            "p95_ms": round(p95 / MS, 3),
            "max_ms": round(max(values) / MS, 3)}


def guest_phases(matched):
    bounds = [(q.reply - g.end, q.start - g.start) for _, g, q in matched]
    try:
        offset, support, _ = overlap_peak(bounds, 0)
    except ValueError:
        return None
    # Use only exact interval orderings for splitting the guest portion.
    # If the two clocks cannot share an offset, the unsplit duration
    # difference is still recorded separately.
    if support < .99 * len(matched):
        return None
    rows = [(g, q, low, high) for (_, g, q), (low, high) in zip(matched, bounds, strict=True)
            if low <= offset <= high]
    assert len(rows) == support
    lower, upper = max(row[2] for row in rows), min(row[3] for row in rows)
    return {
        "accepted_exact_orderings": support,
        "offset_feasible_range_ns": [lower, upper],
        "offset_used_ns": offset,
        "guest_before_host_receives_submit_ms": metric_ms([q.start - g.start - offset for g, q, _, _ in rows]),
        "guest_after_host_sends_reply_ms": metric_ms([g.end + offset - q.reply for g, q, _, _ in rows]),
    }


def overlap(intervals, start, stop):
    return [(min(stop, b) - max(start, a), name)
            for a, b, name in intervals if a < stop and start < b]


def gaps(matched, safepoints):
    rows = []
    for a, b in zip(matched, matched[1:]):
        index, g, q = a
        next_index, follow, next_q = b
        if next_index != index + 1:
            continue
        duration = follow.start - g.end
        if duration < 30 * MS:
            continue
        safe = overlap(safepoints, g.end, follow.start)
        rows.append({"guest_between_ioctls_ms": round(duration / MS, 3),
                     "host_between_submits_ms": round((next_q.start - q.reply) / MS, 3),
                     "safepoint_overlap_ms": round(sum(length for length, _ in safe) / MS, 3),
                     "safepoint_overlaps": [{"name": name, "ms": round(length / MS, 3)} for length, name in safe],
                     "starts_after_host_reply_ns": q.reply})
    return sorted(rows, key=lambda row: row["guest_between_ioctls_ms"], reverse=True)


def longest_window_intervals(snapshots, matched, safe, start, fits):
    receipts = [snap["copy_reply_ns"] for snap in snapshots]
    intervals = sorted(zip(receipts, receipts[1:]), key=lambda pair: pair[1] - pair[0], reverse=True)
    out = []
    for a, b in intervals[:8]:
        # The independently fitted host-to-guest offsets are a few
        # milliseconds wide. Keep near-boundary interpretations coarse.
        sec = (a - start) / NS
        shift = min(fits, key=lambda fit: abs(fit["sample_offset_s"] - sec))["offset_ns"]
        guest_a, guest_b = a - shift, b - shift
        driver = sum(max(0, min(g.end, guest_b) - max(g.start, guest_a)) for _, g, _ in matched)
        qemu = sum(max(0, min(q.reply, b) - max(q.start, a)) for _, _, q in matched)
        covering = overlap(safe, guest_a, guest_b)
        out.append({
            "sample_offset_s": round(sec, 6),
            "window_capture_interval_ms": round((b - a) / MS, 3),
            "guest_submit_ioctls_ms": round(driver / MS, 3),
            "host_command_to_reply_ms": round(qemu / MS, 3),
            "java_execs_started_in_interval": sum(a <= q.start < b for _, _, q in matched),
            "safepoint_overlap_ms": round(sum(length for length, _ in covering) / MS, 3),
            "safepoints": [{"name": name, "ms": round(length / MS, 3)} for length, name in covering],
        })
    return out


def summarize(work):
    result = get(work / "world-and-performance.json")
    m = result["measurement"]
    trace = result["trace"]
    start, end = m["start_ns"], m["end_ns"]
    assert m["eligible"] and 59.99 <= trace["window_seconds"] <= 60.01
    context, = trace["window_source_contexts"]
    host = read_host(work / "virtio-resource.trace", context)
    pid, guests = read_guest(work / "virgl-submit.bin")
    tid, anchors = anchors_for_threads(guests, host)
    matched, fits = align(guests[tid], host, anchors, start, end)
    selected = [q for q in host if start <= q.start and q.reply < end]
    assert selected and len(matched) >= .95 * len(selected), (len(matched), len(selected), fits)

    capacity, safe, gc = capacities_and_safepoints(work / "vm-gc.log")
    expected = result["prepared"]["initial_heap_mib"]
    assert capacity == {"initial": expected << 20, "maximum": result["prepared"]["client_heap_mib"] << 20}, capacity
    safe_first, safe_last = matched[0][1].start, matched[-1][1].end
    assert safe[0][0] < safe_first and safe[-1][1] > safe_last, (safe[0], safe[-1], safe_first, safe_last)
    tails = gaps(matched, safe)
    window_tails = longest_window_intervals(trace["snapshots"], matched, safe, start, fits)
    sampled_safe = overlap(safe, safe_first, safe_last)
    sampled_gc = overlap(gc, safe_first, safe_last)
    measures = {
        "capture_fps": trace["snapshot_replies_per_second"],
        "capture_gaps_ms": trace["snapshot_gaps"],
        "longest_capture_interval_ms": window_tails[0]["window_capture_interval_ms"],
        "f3": m["f3_summary"],
        "guest_initial_heap_mib": expected,
        "guest_max_heap_mib": result["prepared"]["client_heap_mib"],
        "scene": {"position": m["samples"][0]["coords"], "rotation": m["samples"][0]["camera"],
                  "render_distance": m["samples"][0]["render_distance"]},
        "host_adapter": get(work / "host-gl.json"),
        "host_module_sha256": result["host_module"]["module_sha256"],
    }
    return {
        "measures": measures,
        "shutdown": result["clean_shutdown"],
        "audio_error": result["audio_error"],
        "gpu_window_frames": result["window_frames"],
        "same_player": result["same_player"],
        "world_saved": result["world_saved"],
        "position_saved": result["position_saved"],
        "orientation_saved": result["orientation_saved"],
        "guest_pid": pid,
        "guest_tids": {key: len(rows) for key, rows in guests.items()},
        "matched_tid": tid,
        "host_context": context,
        "initial_clock_anchor_count": len(anchors),
        "clock_fits": fits,
        "host_execs_in_sample": len(selected),
        "matched_execs_in_sample": len(matched),
        "ioctl_ms": metric_ms([g.end - g.start for _, g, _ in matched]),
        "host_before_fence_ms": metric_ms([q.fence - q.start for _, _, q in matched]),
        "host_fence_reply_ms": metric_ms([q.reply - q.fence for _, _, q in matched]),
        "ioctl_outside_host_submit_ms": metric_ms([g.end - g.start - (q.reply - q.start) for _, g, q in matched]),
        "guest_phases": guest_phases(matched),
        "safepoint_ms": metric_ms([duration for duration, _ in sampled_safe]),
        "safepoint_causes": dict(Counter(name for _, name in sampled_safe)),
        "gc_pause_ms": metric_ms([duration for duration, _ in sampled_gc]),
        "guest_idle_gaps_over_30ms": len(tails),
        "guest_idle_gaps_over_250ms": sum(row["guest_between_ioctls_ms"] > 250 for row in tails),
        "worst_gap_safepoint_overlap": tails[:12],
        "longest_window_intervals": window_tails,
    }


def input_sha(path):
    files = ("virtio-resource.trace", "virgl-submit.bin", "vm-gc.log", "measurement.json",
             "client.log", "serial.log", "saved-level.dat", "result.json", "identity.json")
    out = {}
    for name in files:
        with open_trace(path / name, "rb") as stream:
            out[name] = hashlib.file_digest(stream, "sha256").hexdigest()
    return out


if __name__ == "__main__":
    work = Path(sys.argv[1]).resolve()
    report = summarize(work)
    report["input_hashes"] = input_sha(work)
    (work / "submit-gap-attribution.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({k: v for k, v in report.items() if k not in
                      ("clock_fits", "worst_gap_safepoint_overlap", "longest_window_intervals", "input_hashes")}, indent=2))
