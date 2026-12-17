# SPDX-License-Identifier: Apache-2.0
"""Join render module samples to Java ioctl calls by their QEMU fence IDs."""
from pathlib import Path
import json
import re
import sys

from attribute_submit_gaps import MS, align, anchors_for_threads, get, guest_phases, metric_ms, read_guest, read_host

LARGE_PACKET = 256 << 10


def read_samples(serial, context):
    def rows(label, columns):
        pattern = rf"virgl reply {label} {context}" + r" (\d+)" * columns + r"(?:\r?\n|$)"
        return [tuple(map(int, row.groups())) for row in re.finditer(pattern, serial)]

    first, = rows("anchors", 7)
    counts, = rows("counters", 3)
    (announced,), = rows("samples", 1)
    samples = rows("sample", 4)
    assert announced == len(samples), ("truncated serial capture", announced, len(samples))
    by_fence = {fence: (status_start, status_end, collect_end)
                for fence, status_start, status_end, collect_end in samples}
    assert len(by_fence) == announced
    return first, counts, by_fence


def clock_from_anchors(anchors):
    first_before, first_ns, first_after, last_before, last_ns, last_after, _ = anchors
    assert 0 < first_before <= first_after < last_before <= last_after and 0 < first_ns < last_ns
    clock_zero = (first_before + first_after) // 2
    ticks = (last_before + last_after) // 2 - clock_zero
    span_ns = last_ns - first_ns

    def decode(tsc):
        return first_ns + (tsc - clock_zero) * span_ns // ticks

    bracket_ns = max(first_after - first_before, last_after - last_before) * span_ns // ticks
    return decode, bracket_ns


def describe_phases(samples):
    return {
        "host_reply_to_status_start_ms": metric_ms([row[0] for row in samples]),
        "status_load_ms": metric_ms([row[1] for row in samples]),
        "status_end_to_collect_end_ms": metric_ms([row[2] for row in samples]),
        "host_reply_to_collect_end_ms": metric_ms([row[0] + row[1] + row[2] for row in samples]),
        "collect_end_to_ioctl_return_ms": metric_ms([row[3] for row in samples]),
    }


def summarize(work):
    result = get(work / "world-and-performance.json")
    start, end = (result["measurement"][key] for key in ("start_ns", "end_ns"))
    context, = result["trace"]["window_source_contexts"]
    raw = (work / "serial.log").read_text(errors="replace")
    clock, counts, samples = read_samples(raw, int(context, 0))
    decode, bracket_ns = clock_from_anchors(clock)
    host = read_host(work / "virtio-resource.trace", context)
    _, groups = read_guest(work / "virgl-submit.bin")
    tid, anchors = anchors_for_threads(groups, host)
    matched, _ = align(groups[tid], host, anchors, start, end)
    pairs = {q.fence_id: (g, q) for _, g, q in matched}
    assert len(pairs) == len(matched)
    phases = guest_phases(matched)
    assert phases, "the guest and QEMU clocks did not support a precise common offset"
    offset = phases["offset_used_ns"]
    lo, hi = phases["offset_feasible_range_ns"]
    # Anchor bracketing and QEMU-to-guest alignment are estimated. Preserve
    # signed differences, including a status read that starts before the host
    # records its reply. Reject records outside their matched ioctl.
    tolerance_ns = max(MS, bracket_ns + hi - lo)
    in_window = [q for q in host if start <= q.start and q.reply < end]
    expected = {q.fence_id for q in in_window} & samples.keys()
    accepted = []
    large = []
    small = []
    worst = None
    for fence in sorted(expected & pairs.keys()):
        g, q = pairs[fence]
        before, after, collected = map(decode, samples[fence])
        if not (g.start - tolerance_ns <= before <= after <= collected <= g.end + tolerance_ns):
            continue
        reply = q.reply - offset
        if collected + tolerance_ns < reply or g.end < reply:
            continue
        row = (before - reply, after - before, collected - after, g.end - collected)
        accepted.append(row)
        if q.size >= LARGE_PACKET:
            large.append(row)
        else:
            small.append(row)
        if worst is None or g.end - reply > worst["reply_to_return_ns"]:
            worst = {"fence": fence, "size": q.size, "reply_to_return_ns": g.end - reply, "segments_ns": row}
    waits, status_reads, sleeps = counts
    all_large = sum(q.size >= LARGE_PACKET for q in in_window)
    valid = [(g, q) for _, g, q in matched if q.reply - g.end <= offset <= q.start - g.start]
    return {
        "context": context,
        "fenced_render_waits_since_last_context_open": waits,
        "pci_status_reads_since_last_context_open": status_reads,
        "timed_sleeps_since_last_context_open": sleeps,
        "pci_status_reads_per_render_wait": round(status_reads / waits, 4),
        "reported_samples_whole_context": len(samples),
        "sample_capacity_drops_all_contexts": clock[-1],
        "samples_in_window": len(expected),
        "samples_matched_and_ordered": len(accepted),
        "host_packets_in_window": {"less_than_256_kib": len(in_window) - all_large, "at_least_256_kib": all_large},
        "phase_samples_by_size": {"less_than_256_kib": len(small), "at_least_256_kib": len(large)},
        "anchor_bracket_ns": bracket_ns,
        "host_clock_offset_range_ns": [lo, hi],
        "pair_tolerance_ns": tolerance_ns,
        "timing_samples_qualified": len(accepted) >= 20 and len(accepted) >= 0.85 * len(expected)
                                   and bracket_ns <= 5 * MS,
        "sampled_packets": describe_phases(accepted),
        "packets_less_than_256_kib": describe_phases(small),
        "packets_at_least_256_kib": describe_phases(large),
        "reply_to_java_return_all_matches_by_size_ms": {
            "less_than_256_kib": metric_ms([g.end + offset - q.reply for g, q in valid if q.size < LARGE_PACKET]),
            "at_least_256_kib": metric_ms([g.end + offset - q.reply for g, q in valid if q.size >= LARGE_PACKET]),
        },
        "slowest_sample_after_host_reply": worst,
    }


if __name__ == "__main__":
    work = Path(sys.argv[1]).resolve()
    report = json.dumps(summarize(work), indent=2) + "\n"
    (work / "reply-phases.json").write_text(report)
    print(report, end="")
