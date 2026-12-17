# SPDX-License-Identifier: Apache-2.0
"""Join intermediate VirtIO submits even when Java returns before GPU completion."""
from collections import Counter
from pathlib import Path
import json
import re
import sys

from attribute_submit_gaps import (
    LINE, NS, get, guest_phases, input_sha, metric_ms, ns, open_trace, read_guest, read_host, unique_streaks,
)

RESOURCE_SHAPE = re.compile(r"res (\S+), fmt \S+, w (\d+), h (\d+), d (\d+)")
RESOURCE_ATTACHMENT = re.compile(r"ctx (\S+), res (\S+)")


def pair_in_order(groups, host, start, end):
    signatures = unique_streaks(host)
    votes = Counter()
    for tid, guest in groups.items():
        for key, guest_index in unique_streaks(guest).items():
            host_index = signatures.get(key)
            if host_index is not None and abs(guest[guest_index].real - host[host_index].start) < 10 * NS:
                votes[tid, host_index - guest_index] += 1
    assert votes
    best = votes.most_common(2)
    assert len(best) == 1 or best[0][1] > best[1][1], best
    (tid, displacement), anchors = best[0]
    records = groups[tid]
    expected = [(index, event) for index, event in enumerate(host)
                if start <= event.start and event.reply < end]
    assert expected and anchors >= 8
    matches = [(index, records[index - displacement], event)
               for index, event in expected if 0 <= index - displacement < len(records)
               and records[index - displacement].size == event.size]
    assert len(matches) >= .99 * len(expected), (len(matches), len(expected), tid, displacement)
    assert all(guest.flags is not None for _, guest, _ in matches)
    return matches, tid, len(expected), anchors


def resource_creations(path, start, end):
    counts = Counter()
    shapes = {}
    owners = {}
    with open_trace(path, "rt") as stream:
        for line in stream:
            row = LINE.fullmatch(line.rstrip("\n"))
            if row and row[2] == "virtio_gpu_cmd_res_create_3d" and start <= ns(row[1]) < end:
                shape = RESOURCE_SHAPE.fullmatch(row[3])
                assert shape, row[3]
                resource, *dimensions = shape.groups()
                shapes[resource] = "x".join(dimensions)
                counts[shapes[resource]] += 1
            if row and row[2] == "virtio_gpu_cmd_ctx_res_attach":
                attach = RESOURCE_ATTACHMENT.fullmatch(row[3])
                if attach and attach[2] in shapes:
                    owners.setdefault(attach[2], attach[1])
    by_shape = {}
    for resource, shape in shapes.items():
        by_shape.setdefault(shape, Counter())[owners.get(resource, "unattached")] += 1
    return {"total": sum(counts.values()), "shapes": dict(counts), "first_contexts_by_shape": by_shape}


def analyze(work):
    observed = get(work / "world-and-performance.json")
    measurement, window_trace = observed["measurement"], observed["trace"]
    start, end = measurement["start_ns"], measurement["end_ns"]
    assert measurement["eligible"] and 59.99 <= window_trace["window_seconds"] <= 60.01
    context, = window_trace["window_source_contexts"]
    trace = work / "virtio-resource.trace"
    host = read_host(trace, context)
    pid, groups = read_guest(work / "virgl-submit.bin")
    matched, tid, expected, anchors = pair_in_order(groups, host, start, end)
    fenced = [(i, g, q) for i, g, q in matched if g.flags & 2]
    unfenced = [(i, g, q) for i, g, q in matched if not g.flags]
    assert fenced and unfenced
    clock = guest_phases(fenced)
    assert clock, "explicit fence calls must still enclose the matching host reply"
    low, high = clock["offset_feasible_range_ns"]
    assert all(g.start + low <= q.start for _, g, q in unfenced)
    ahead = [q.reply - g.end - high for _, g, q in unfenced if g.end + high < q.reply]
    unfenced_to_fenced = []
    pending_at_next_exec = []
    reply_to_fenced = []
    for (i, g, q), (j, follow, _) in zip(matched, matched[1:]):
        if not g.flags and follow.flags & 2 and j == i + 1:
            unfenced_to_fenced.append(follow.start - g.end)
            if follow.start + high < q.reply:
                pending_at_next_exec.append(q.reply - follow.start - high)
            if follow.start + low >= q.reply:
                reply_to_fenced.append(follow.start + low - q.reply)
    frames = window_trace["completed_native_window_snapshot_fences"]
    return {
        "render_pid": pid, "render_tid": tid, "context": context, "sequence_anchors": anchors,
        "host_execs": expected, "paired_execs": len(matched),
        "unfenced_execs": len(unfenced), "explicit_fence_execs": len(fenced),
        "capture_frames": frames, "capture_rate": window_trace["snapshot_replies_per_second"],
        "capture_gaps": window_trace["snapshot_gaps"], "f3": measurement["f3_summary"],
        "fenced_clock": clock,
        "unfenced_ioctl_ms": metric_ms([g.end - g.start for _, g, _ in unfenced]),
        "fenced_ioctl_ms": metric_ms([g.end - g.start for _, g, _ in fenced]),
        "unfenced_return_to_next_fenced_ioctl_ms": metric_ms(unfenced_to_fenced),
        "unfenced_return_ahead_of_host_reply_at_least_ms": metric_ms(ahead),
        "previous_unfenced_reply_pending_at_next_fenced_ioctl_at_least_ms": metric_ms(pending_at_next_exec),
        "previous_unfenced_reply_to_next_fenced_ioctl_at_least_ms": metric_ms(reply_to_fenced),
        "unfenced_host_request_to_reply_ms": metric_ms([q.reply - q.start for _, _, q in unfenced]),
        "fenced_host_request_to_reply_ms": metric_ms([q.reply - q.start for _, _, q in fenced]),
        "host_request_to_reply_ms": metric_ms([q.reply - q.start for _, _, q in matched]),
        "sum_ioctl_time_per_capture_ms": round(sum(g.end - g.start for _, g, _ in matched) / (1e6 * frames), 3),
        "resource_creations": resource_creations(trace, start, end),
        "input_hashes": input_sha(work),
    }


if __name__ == "__main__":
    work = Path(sys.argv[1]).resolve()
    report = analyze(work)
    (work / "unfenced-exec-attribution.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({key: value for key, value in report.items() if key != "input_hashes"}, indent=2))
