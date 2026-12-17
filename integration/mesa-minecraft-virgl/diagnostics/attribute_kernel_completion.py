# SPDX-License-Identifier: Apache-2.0
"""Match the diagnostic kernel's render submission records to Java and QEMU."""
from bisect import bisect_left, bisect_right
from collections import Counter
from pathlib import Path
import gzip
import hashlib
import json
import struct
import sys

from attribute_render_thread import tsc_clock
from attribute_submit_gaps import MS, NS, align, anchors_for_threads, get, guest_phases, metric_ms, read_guest, read_host

HEADER = struct.Struct("<8s4I")
RECORD = struct.Struct("<19Q4I2i4IiI")
FIELDS = (
    "ioctl_entry", "anchor_after", "anchor_boot", "lock_attempt", "locked",
    "enqueue_attempt", "worker_enter", "backend_complete", "completion_publish", "notify_end",
    "wait_complete", "unlocked", "sync_begin", "sync_end", "copy_end", "ioctl_end",
    "wait_attempt", "wait_queued", "wait_resumed", "registrations", "notifications",
    "wait_cpu", "status_on_notify", "wake_cpu", "wait_result",
    "context", "tid", "bytes", "flags", "result", "caller_done",
)
STAMPS = (*FIELDS[:2], *FIELDS[3:19])
PHASES = {
    "file_lock": ("lock_attempt", "locked"),
    "executor_admission_and_queue": ("enqueue_attempt", "worker_enter"),
    "backend_callback": ("worker_enter", "backend_complete"),
    "completion_publication": ("backend_complete", "completion_publish"),
    "notification": ("completion_publish", "notify_end"),
    "publication_to_wait_resumed": ("completion_publish", "wait_resumed"),
    "publication_to_observed_completion": ("completion_publish", "wait_complete"),
    "wait_resume_to_observed_completion": ("wait_resumed", "wait_complete"),
    "observed_completion_to_file_unlock": ("wait_complete", "unlocked"),
    "file_unlock_to_sync_setup": ("unlocked", "sync_begin"),
    "sync_file_publication": ("sync_begin", "sync_end"),
    "sync_end_to_guest_writeback": ("sync_end", "copy_end"),
    "guest_writeback_to_kernel_return": ("copy_end", "ioctl_end"),
}


def ledger_bytes(path):
    return path.read_bytes() if path.is_file() else gzip.decompress(path.with_suffix(".bin.gz").read_bytes())


def read_ledger(path):
    raw = ledger_bytes(path)
    magic, width, capacity, issued, reserved = HEADER.unpack_from(raw)
    assert magic == b"XXJRTRN1" and width == RECORD.size and reserved == 0
    assert 0 < issued <= capacity and len(raw) == HEADER.size + capacity * width
    limit = HEADER.size + issued * width
    return [dict(zip(FIELDS, row, strict=True)) for row in RECORD.iter_unpack(raw[HEADER.size:limit])]


def ledger_clock(rows):
    anchors = [((row["ioctl_entry"] + row["anchor_after"]) // 2, row["anchor_boot"]) for row in rows
               if row["anchor_boot"] and row["anchor_after"] > row["ioctl_entry"]]
    return tsc_clock(anchors)


def decode_rows(rows, convert):
    return [{key: convert(value) if key in STAMPS and value else value for key, value in row.items()} for row in rows]


def attach_kernel_rows(matched, kernel_rows):
    indexed = sorted(kernel_rows, key=lambda entry: entry["ioctl_entry"])
    entries = [entry["ioctl_entry"] for entry in indexed]
    seen = -1
    result = []
    for _, guest, host in matched:
        left = bisect_left(entries, guest.start - MS)
        right = bisect_right(entries, guest.end + MS)
        candidates = [index for index in range(max(seen + 1, left), right)
                      if indexed[index]["bytes"] == guest.size
                      and indexed[index]["ioctl_end"] <= guest.end + MS]
        if len(candidates) == 1:
            seen = candidates[0]
            result.append((guest, host, indexed[seen]))
    return result


def phase_durations(row):
    return {name: round((row[last] - row[first]) / MS, 3)
            for name, (first, last) in PHASES.items() if row[first] and row[last]}


def completion_alignment(work, warmup_seconds=0):
    observed = get(work / "world-and-performance.json")
    measurement, trace = observed["measurement"], observed["trace"]
    start, end = (measurement[key] for key in ("start_ns", "end_ns"))
    assert measurement["eligible"] and 59.99 <= trace["window_seconds"] <= 60.01
    if warmup_seconds:
        assert 0 < warmup_seconds <= measurement["warmup_seconds"]
        start, end = start - warmup_seconds * NS, start
    context, = trace["window_source_contexts"]
    host = read_host(work / "virtio-resource.trace", context)
    _, guests = read_guest(work / "virgl-submit.bin")
    tid, anchors = anchors_for_threads(guests, host)
    matched, fits = align(guests[tid], host, anchors, start, end)
    expected = sum(start <= event.start and event.reply < end for event in host)
    assert expected and len(matched) >= 0.95 * expected
    refined = guest_phases(matched)
    shift = refined["offset_used_ns"] if refined else fits[len(fits) // 2]["offset_ns"]

    raw = read_ledger(work / "kernel-completion.bin")
    convert, clock = ledger_clock(raw)
    rows = decode_rows(raw, convert)
    selected = [row for row in rows if row["context"] == int(context, 0) and row["tid"] == tid
                and row["caller_done"] and row["notify_end"] and row["result"] == 0]
    linked = attach_kernel_rows(matched, selected)
    assert len(linked) >= 0.98 * len(matched), (len(linked), len(matched), Counter(row["context"] for row in rows))
    metadata = {
        "context": context,
        "render_tid": tid,
        "issued_kernel_records": len(raw),
        "completed_records_for_render_thread": len(selected),
        "host_execs_in_sample": expected,
        "matched_guest_execs_in_sample": len(matched),
        "execs_with_kernel_record": len(linked),
        "tsc_clock": clock,
        "host_clock_offset_source": "exact ioctl order" if refined else "window midpoint",
    }
    return linked, start, shift, convert, metadata


def summarize(work):
    linked, start, shift, _, metadata = completion_alignment(work)
    timings = {name: metric_ms([row[last] - row[first] for _, _, row in linked if row[first] and row[last]])
               for name, (first, last) in PHASES.items()}
    ordered = [(guest, host, row) for guest, host, row in linked
               if host.reply - guest.end <= shift <= host.start - guest.start]
    cross_clock = {
        "accepted_orderings": len(ordered),
        "worker_entry_to_host_submit": metric_ms([host.start - shift - row["worker_enter"] for _, host, row in ordered]),
        "host_reply_to_backend_completion": metric_ms([row["backend_complete"] + shift - host.reply
                                                        for _, host, row in ordered]),
        "host_reply_to_completion_publication": metric_ms([row["completion_publish"] + shift - host.reply
                                                            for _, host, row in ordered]),
        "host_reply_to_java_return": metric_ms([guest.end + shift - host.reply for guest, host, _ in ordered]),
    }

    ranked = sorted(linked, key=lambda entry: entry[0].end + shift - entry[1].reply, reverse=True)
    longest = []
    for guest, event, row in ranked[:12]:
        returned = guest.end + shift
        longest.append({
            "fence": event.fence_id,
            "bytes": event.size,
            "reply_offset_s": round((event.reply - start) / NS, 6),
            "guest_ioctl_ms": round((guest.end - guest.start) / MS, 3),
            "host_submit_to_reply_ms": round((event.reply - event.start) / MS, 3),
            "reply_to_publication_ms": round((row["completion_publish"] + shift - event.reply) / MS, 3),
            "reply_to_java_return_ms": round((returned - event.reply) / MS, 3),
            "published_on_host_clock_ns": row["completion_publish"] + shift,
            "returned_on_host_clock_ns": returned,
            "phases_ms": phase_durations(row),
            "wait": {key: row[key] for key in ("registrations", "notifications", "wait_cpu",
                       "status_on_notify", "wake_cpu", "wait_result")},
        })
    return {
        **metadata,
        "timing_ms": timings,
        "host_relative_timing_ms": cross_clock,
        "wait_observations": {
            "with_registered_waiter": sum(bool(row["registrations"]) for _, _, row in linked),
            "with_notify_match": sum(bool(row["notifications"]) for _, _, row in linked),
            "with_wait_to_start_handoff": sum(row["notifications"] and row["wake_cpu"] >= 0 for _, _, row in linked),
            "wait_cpus": dict(Counter(row["wait_cpu"] for _, _, row in linked if row["registrations"])),
        },
        "slowest_returns": longest,
        "kernel_completion_sha256": hashlib.sha256(ledger_bytes(work / "kernel-completion.bin")).hexdigest(),
    }


if __name__ == "__main__":
    work = Path(sys.argv[1]).resolve()
    report = summarize(work)
    (work / "kernel-completion-attribution.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({key: value for key, value in report.items() if key != "slowest_returns"}, indent=2))
