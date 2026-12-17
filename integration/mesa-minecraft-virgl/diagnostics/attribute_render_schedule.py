# SPDX-License-Identifier: Apache-2.0
"""Pair recorded render wakes with the target CPU's scheduling decisions."""
from bisect import bisect_left, bisect_right
from collections import Counter
from pathlib import Path
from typing import NamedTuple
import gzip
import hashlib
import json
import struct
import sys

from attribute_kernel_completion import completion_alignment
from attribute_submit_gaps import MS, NS, metric_ms

HEADER = struct.Struct("<8s8I4Q")
DECISION = struct.Struct("<5Q8I")
WAKE = struct.Struct("<4Q6I")
RESCHEDULE_IPI = 0xE1
GATE_CLOSED = 1
SELECTED = 3


class Decision(NamedTuple):
    entered: int
    exited: int
    average_vruntime: int
    chosen_vruntime: int
    chosen_deadline: int
    previous_tid: int
    chosen_tid: int
    next_tid: int
    vector: int
    outcome: int
    queue_size: int
    disabled_depth: int
    reserved: int


class Wake(NamedTuple):
    begin: int
    end: int
    vruntime: int
    deadline: int
    tid: int
    previous_tid: int
    target_cpu: int
    source_cpu: int
    group_status: int
    reserved: int


def read_scheduler(path, convert, used_cpus):
    raw = path.read_bytes() if path.is_file() else gzip.decompress(path.with_suffix(".bin.gz").read_bytes())
    (magic, cpus, slots, width, wake_slots, wake_width, woke, spare0, spare1, *issued) = HEADER.unpack_from(raw)
    assert (magic, cpus, width, wake_width, spare0, spare1) == (b"XJRSCHD1", 4, DECISION.size, WAKE.size, 0, 0)
    decision_base = HEADER.size
    wake_base = decision_base + cpus * slots * width
    assert 0 < woke <= wake_slots and len(raw) == wake_base + wake_slots * wake_width

    decisions = {}
    for cpu in sorted(used_cpus):
        assert 0 <= cpu < cpus
        first = max(0, issued[cpu] - slots)
        base = decision_base + cpu * slots * width
        samples = [Decision(*DECISION.unpack_from(raw, base + (i % slots) * width)) for i in range(first, issued[cpu])]
        assert samples and all(0 < row.entered <= row.exited and not row.reserved and row.outcome <= SELECTED
                               for row in samples)
        decisions[cpu] = sorted((row._replace(entered=convert(row.entered), exited=convert(row.exited))
                                 for row in samples), key=lambda row: row.entered)
    wakes = [Wake(*WAKE.unpack_from(raw, wake_base + i * wake_width)) for i in range(woke)]
    wakes = [row._replace(begin=convert(row.begin), end=convert(row.end)) for row in wakes if row.begin]
    assert all(row.begin <= row.end and row.tid and row.deadline >= row.vruntime and not row.reserved for row in wakes)
    return decisions, sorted(wakes, key=lambda row: row.begin), issued, hashlib.sha256(raw).hexdigest()


def wait_details(row, wake, interrupts):
    publish, resume, tid = row["completion_publish"], row["wait_resumed"], row["tid"]
    handoff = next((event for event in interrupts
                    if event.previous_tid != tid and event.next_tid == tid and event.exited <= resume), None)
    before = [event for event in interrupts if handoff is None or event.entered < handoff.entered]
    ipi = next((event for event in interrupts if event.vector == RESCHEDULE_IPI and event.entered >= wake.begin), None)
    selections = [event for event in before if event.outcome == SELECTED and event.chosen_tid != tid]
    earlier_deadline = [event for event in selections if event.chosen_tid and event.chosen_deadline < wake.deadline]
    entries = sorted({publish, *(max(event.entered, publish) for event in interrupts), resume})
    return {
        "publication_to_wait_resume_ms": round((resume - publish) / MS, 3),
        "publication_to_reschedule_request_ms": round((wake.begin - publish) / MS, 3),
        "request_to_first_reschedule_vector_ms": round((ipi.entered - wake.begin) / MS, 3) if ipi else None,
        "publication_to_first_irq_ms": round((max(interrupts[0].entered, publish) - publish) / MS, 3)
        if interrupts else None,
        "publication_to_handoff_entry_ms": round((max(handoff.entered, publish) - publish) / MS, 3)
        if handoff else None,
        "handoff_entry_to_exit_ms": round((handoff.exited - handoff.entered) / MS, 3) if handoff else None,
        "handoff_exit_to_wait_resume_ms": round((resume - handoff.exited) / MS, 3) if handoff else None,
        "max_gap_between_observed_entries_ms": round(max(b - a for a, b in zip(entries, entries[1:])) / MS, 3),
        "longest_irq_service_ms": round(max((event.exited - event.entered for event in interrupts), default=0) / MS, 3),
        "interrupts": len(interrupts),
        "gate_closed": sum(event.outcome == GATE_CLOSED for event in before),
        "max_disabled_depth": max((event.disabled_depth for event in before), default=0),
        "other_selections": len(selections),
        "other_selections_with_lower_average_vruntime": sum(wake.vruntime > event.average_vruntime
                                                          for event in selections),
        "other_selections_with_earlier_deadline": len(earlier_deadline),
        "other_selected_tids": dict(Counter(event.chosen_tid for event in selections)),
        "max_run_queue_entries": max((event.queue_size for event in interrupts), default=0),
        "waker_cpu": wake.source_cpu,
        "waiter_cpu": wake.target_cpu,
        "last_current_at_wake": wake.previous_tid,
        "waiter_vruntime_ns": wake.vruntime,
        "waiter_deadline_ns": wake.deadline,
        "waiter_process_status": wake.group_status,
    }


def host_cpu_observation(samples, stamps, cpu, start, end):
    first = bisect_left(stamps, start)
    last = bisect_right(stamps, end) - 1
    if last <= first:
        return None
    start_cpu, end_cpu = samples[first][cpu + 2], samples[last][cpu + 2]
    elapsed = stamps[last] - stamps[first]
    runtime, runnable_wait, slices = (b - a for a, b in zip(start_cpu, end_cpu, strict=True))
    assert elapsed > 0 and min(runtime, runnable_wait, slices) >= 0
    return {"covered_ms": round(elapsed / MS, 3), "running_ms": round(runtime / MS, 3),
            "runnable_wait_ms": round(runnable_wait / MS, 3), "dispatches": slices}


def pair_waits(successful, host_window, shift, decision_rows, wakes, host_samples):
    starts = {cpu: [row.entered for row in stamps] for cpu, stamps in decision_rows.items()}
    wake_starts = [row.begin for row in wakes]
    host_stamps = [row[0] for row in host_samples]
    assert all(a < b for a, b in zip(host_stamps, host_stamps[1:]))
    combined = []
    misses = Counter()
    for event, row in successful:
        publish, resume, cpu, tid = (row[key] for key in ("completion_publish", "wait_resumed", "wake_cpu", "tid"))
        if not publish < resume or publish < starts[cpu][0]:
            misses["outside_retained_scheduler_history"] += 1
            continue
        left = bisect_left(wake_starts, publish)
        right = bisect_right(wake_starts, row["notify_end"])
        candidates = [wake for wake in wakes[left:right] if (wake.tid, wake.target_cpu) == (tid, cpu)
                      and wake.end <= row["notify_end"]]
        if len(candidates) != 1:
            misses["ambiguous_or_missing_wake"] += 1
            continue
        left = max(0, bisect_left(starts[cpu], publish) - 1)
        right = bisect_right(starts[cpu], resume)
        decisions = [item for item in decision_rows[cpu][left:right] if item.exited > publish]
        info = wait_details(row, candidates[0], decisions)
        host = host_cpu_observation(host_samples, host_stamps, cpu, publish + shift, resume + shift)
        if host:
            info["host_waiter_vcpu_during_wait"] = host
        combined.append({"fence": event.fence_id, "offset_s": round((event.reply - host_window) / NS, 6), **info})
    assert combined
    combined.sort(key=lambda row: row["publication_to_wait_resume_ms"], reverse=True)
    return combined, dict(misses)


def observed_wakes(pairs):
    return [(event, row) for _, event, row in pairs if row["wake_cpu"] >= 0 and row["wait_resumed"]]


def analyze_scheduler(work):
    pairs, host_window, shift, convert, completion = completion_alignment(work)
    warmup, warmup_start, warmup_shift, _, _ = completion_alignment(work, warmup_seconds=30)
    successful, warmup_wakes = observed_wakes(pairs), observed_wakes(warmup)
    assert successful and warmup_wakes
    decision_rows, wakes, issued, digest = read_scheduler(
        work / "kernel-scheduler.bin", convert, {row["wake_cpu"] for _, row in successful + warmup_wakes})
    host_path = work / "host-vcpu-timeline.jsonl"
    host_samples = [json.loads(line) for line in host_path.read_text().splitlines()] if host_path.is_file() else []
    combined, misses = pair_waits(successful, host_window, shift, decision_rows, wakes, host_samples)
    warmup_combined, warmup_misses = pair_waits(
        warmup_wakes, warmup_start, warmup_shift, decision_rows, wakes, host_samples)
    fields = ("publication_to_wait_resume_ms", "publication_to_first_irq_ms", "request_to_first_reschedule_vector_ms",
              "publication_to_handoff_entry_ms", "handoff_entry_to_exit_ms", "handoff_exit_to_wait_resume_ms")
    return {
        "render_tid": completion["render_tid"],
        "successful_wakes_in_sample": len(successful),
        "paired_wakes_with_retained_scheduler_history": len(combined),
        "pairing_misses": misses,
        "scheduler_irq_entries_written": list(issued),
        "retained_on_observed_cpus": {cpu: len(rows) for cpu, rows in decision_rows.items()},
        "wakes_logged": len(wakes),
        "waker_to_waiter_cpu_pairs": dict(Counter(f"{row['waker_cpu']}->{row['waiter_cpu']}" for row in combined)),
        "pairs_with_handoff": sum(row["publication_to_handoff_entry_ms"] is not None for row in combined),
        "timings_ms": {field: metric_ms([round(row[field] * MS) for row in combined if row[field] is not None])
                       for field in fields},
        "longest_waits": combined[:12],
        "final_30_seconds_of_warmup": {
            "successful_wakes": len(warmup_wakes),
            "paired_wakes_with_retained_scheduler_history": len(warmup_combined),
            "pairing_misses": warmup_misses,
            "longest_waits": warmup_combined[:5],
        },
        "scheduler_ledger_sha256": digest,
    }


if __name__ == "__main__":
    work = Path(sys.argv[1]).resolve()
    report = analyze_scheduler(work)
    (work / "kernel-scheduler-attribution.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({key: value for key, value in report.items() if key != "longest_waits"}, indent=2))
