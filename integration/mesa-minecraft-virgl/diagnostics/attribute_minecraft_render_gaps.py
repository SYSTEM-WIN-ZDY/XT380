# SPDX-License-Identifier: Apache-2.0
"""Cross-check adjacent Minecraft render-submit gaps against guest scheduling."""

from bisect import bisect_right
import argparse
import gzip
import hashlib
import json
import math
from pathlib import Path
import statistics

from attribute_kernel_completion import completion_alignment
from attribute_render_schedule import host_cpu_observation, read_scheduler
from attribute_submit_gaps import MS, capacities_and_safepoints, overlap, read_guest

CURRENT_MIN_AVAILABLE_MEMORY_KIB = 7 * 1024 * 1024


def percentile(values, percentile_value):
    if not values:
        return None
    ordered = sorted(values)
    return ordered[math.ceil(percentile_value * len(ordered)) - 1]


def distribution(values):
    if not values:
        return None
    return {
        "count": len(values),
        "median_ms": statistics.median(values),
        "p95_nearest_rank_ms": percentile(values, 0.95),
        "p99_nearest_rank_ms": percentile(values, 0.99),
        "max_ms": max(values),
    }


def split_scheduler_interval(start, end, events, starts, exits, render_tid):
    """Partition a gap into render-task, other-task, and interrupt intervals."""
    first = bisect_right(exits, start)
    prior_index = first - 1
    active_tid = events[prior_index].next_tid if prior_index >= 0 else None
    cursor = start
    render_ns = 0
    other_ns = 0
    interrupt_ns = 0
    index = first

    while index < len(events) and starts[index] < end:
        event = events[index]
        if cursor < event.entered:
            duration = event.entered - cursor
            if active_tid == render_tid:
                render_ns += duration
            elif active_tid is None:
                raise ValueError("The scheduler ledger does not cover a frame gap")
            else:
                other_ns += duration

        interrupt_start = max(cursor, event.entered)
        interrupt_end = min(end, event.exited)
        interrupt_ns += max(0, interrupt_end - interrupt_start)
        cursor = max(cursor, interrupt_end)
        active_tid = event.next_tid
        index += 1

    if cursor < end:
        if active_tid == render_tid:
            render_ns += end - cursor
        elif active_tid is None:
            raise ValueError("The scheduler ledger does not cover a frame gap")
        else:
            other_ns += end - cursor

    if render_ns + other_ns + interrupt_ns != end - start:
        raise ValueError("Scheduler intervals do not partition the full frame gap")
    return render_ns, other_ns, interrupt_ns


def verify_digest(run, filename, expected):
    path = run / filename
    if path.is_file():
        data = path.read_bytes()
    else:
        compressed = path.with_suffix(path.suffix + ".gz")
        data = gzip.decompress(compressed.read_bytes())
    actual = hashlib.sha256(data).hexdigest()
    if actual != expected:
        raise ValueError(f"Unexpected source digest for {filename}")
    return actual


def analyze(run, source_evidence):
    evidence = json.loads(source_evidence.read_text())
    if evidence["date"] != "2026-12-05" or evidence["scope"] != (
            "Single native Wayland Minecraft 1.20.4 + Java 17 scheduler observation"):
        raise ValueError("Expected the archived 2026-12-05 Minecraft scheduler run")

    source_hashes = {
        name: verify_digest(run, name, digest)
        for name, digest in evidence["input_hashes"].items()
        if name in {"virgl-submit.bin", "measurement.json", "result.json", "vm-gc.log",
                    "host-vcpu-timeline.jsonl"}
    }
    stored_hashes = {
        "kernel-scheduler.bin": hashlib.sha256(gzip.decompress((run / "kernel-scheduler.bin.gz").read_bytes())).hexdigest(),
        "kernel-completion.bin": hashlib.sha256(gzip.decompress((run / "kernel-completion.bin.gz").read_bytes())).hexdigest(),
    }
    if stored_hashes != {
            name: evidence["input_hashes"][name]
            for name in stored_hashes
    }:
        raise ValueError("Archived scheduler and completion ledgers do not match their evidence hashes")

    pairs, sample_start, shift, convert, metadata = completion_alignment(run)
    result = json.loads((run / "world-and-performance.json").read_text())
    measurement = result["measurement"]
    sample_end = measurement["end_ns"]
    guest_sample_start = sample_start - shift
    guest_sample_end = sample_end - shift
    if metadata["render_tid"] != evidence["completion"]["render_tid"]:
        raise ValueError("The submit stream does not match the archived render thread")
    if not measurement["eligible"]:
        raise ValueError("Expected the qualified scheduler diagnostic window")

    _, guest_groups = read_guest(run / "virgl-submit.bin")
    guest_rows = guest_groups[metadata["render_tid"]]
    guest_indices = {row: index for index, row in enumerate(guest_rows)}
    cpu, = {row[2]["wait_cpu"] for row in pairs}
    if cpu != 3:
        raise ValueError("Expected the render waiter on guest CPU 3 in this recording")

    decisions, _, issued, scheduler_digest = read_scheduler(run / "kernel-scheduler.bin", convert, {cpu})
    events = decisions[cpu]
    if any(previous.exited > following.entered or previous.next_tid != following.previous_tid
           for previous, following in zip(events, events[1:])):
        raise ValueError("The retained scheduler history overlaps or changes current task without a record")
    starts = [event.entered for event in events]
    exits = [event.exited for event in events]
    if not starts or starts[0] > guest_sample_start or events[-1].exited < guest_sample_end:
        raise ValueError("The retained scheduler history does not span the sample window")

    host_samples = [json.loads(line) for line in (run / "host-vcpu-timeline.jsonl").read_text().splitlines()]
    host_stamps = [row[0] for row in host_samples]
    _, safepoints, _ = capacities_and_safepoints(run / "vm-gc.log")
    host_observations = measurement["host_observations"]
    if not host_observations or not host_samples:
        raise ValueError("The source sample is missing its host observations")
    if any(left >= right for left, right in zip(host_stamps, host_stamps[1:])):
        raise ValueError("Host vCPU timeline timestamps are not increasing")
    owned_qemu = result["host_module"]["pid"], result["host_module"]["start_ticks"]
    host_activity = any(
        row["root_lock_present"] or row["windows_vms"] or row["active_peer_test_jobs"] or
        row["build_or_archive_jobs"] or
        [(vm["pid"], vm["start_ticks"]) for vm in row["linux_vms"]] != [owned_qemu]
        for row in host_observations
    )
    minimum_memory_kib = min(row["available_memory_kib"] for row in host_observations)
    gaps = []
    for (frame, prior, _), (next_frame, next_submit, _) in zip(pairs, pairs[1:]):
        if guest_indices[next_frame] != guest_indices[frame] + 1:
            continue
        start, end = frame.end, next_frame.start
        if not start < end:
            raise ValueError("Adjacent render ioctls are out of order")
        render_ns, other_ns, irq_ns = split_scheduler_interval(start, end, events, starts, exits,
                                                              metadata["render_tid"])
        gc_spans = overlap(safepoints, start, end)
        host = host_cpu_observation(host_samples, host_stamps, cpu, start + shift, end + shift)
        gaps.append({
            "sample_offset_s": (prior.reply - sample_start) / 1_000_000_000,
            "frame_time_ms": (end - start) / MS,
            "render_thread_current_ms": render_ns / MS,
            "other_guest_task_current_ms": other_ns / MS,
            "scheduler_interrupt_ms": irq_ns / MS,
            "render_submit_fence": prior.fence_id,
            "next_render_submit_fence": next_submit.fence_id,
            "guest_vcpu": cpu,
            "safepoint_overlap": [{"name": name, "duration_ms": duration / MS}
                                  for duration, name in gc_spans],
            "host_vcpu_schedstat": host,
        })

    if len(gaps) != evidence["completion"]["host_execs_in_sample"] - 1:
        raise ValueError("Every adjacent Java submit pair must be matched to the scheduler trace")
    longest = sorted(gaps, key=lambda row: row["frame_time_ms"], reverse=True)
    evidence_output = {
        "schema": 1,
        "date": "2026-12-06",
        "scope": "Offline scheduler-current-task cross-check of the 2026-12-05 traced submit sample",
        "qualification": {
            "performance_comparison": False,
            "source_sample_eligible": measurement["eligible"],
            "measurement_host_activity": host_activity,
            "meets_current_host_admission": not host_activity and
            minimum_memory_kib >= CURRENT_MIN_AVAILABLE_MEMORY_KIB,
            "sample_seconds": measurement["duration_seconds"],
            "f3_median_fps": measurement["f3_summary"]["median"],
            "f3_count": measurement["f3_summary"]["count"],
            "host_observation_count": len(host_observations),
            "minimum_available_memory_kib": minimum_memory_kib,
        },
        "coverage": {
            "matched_submit_gaps": len(gaps),
            "retained_scheduler_decisions_vcpu3": len(events),
            "decision_ring_issued": issued[cpu],
            "current_task_transitions_continuous": True,
            "partitioned_intervals": ["render thread recorded as current", "other guest task recorded as current",
                                       "scheduler interrupt"],
        },
        "gap_timing_ms": {
            "submit_to_submit": distribution([row["frame_time_ms"] for row in gaps]),
            "render_thread_current": distribution([row["render_thread_current_ms"] for row in gaps]),
            "other_guest_task_current": distribution([row["other_guest_task_current_ms"] for row in gaps]),
            "scheduler_interrupt": distribution([row["scheduler_interrupt_ms"] for row in gaps]),
        },
        "longest_gaps": longest[:12],
        "integrity": {
            "input_sha256": source_hashes,
            "diagnostic_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
            "source_evidence_sha256": hashlib.sha256(source_evidence.read_bytes()).hexdigest(),
            "scheduler_ledger_sha256": stored_hashes["kernel-scheduler.bin"],
            "completion_ledger_sha256": stored_hashes["kernel-completion.bin"],
            "recomputed_scheduler_attribution_sha256": hashlib.sha256(
                (run / "kernel-scheduler-attribution.json").read_bytes()).hexdigest(),
            "completion_alignment_render_tid": metadata["render_tid"],
            "scheduler_decode_sha256": scheduler_digest,
        },
        "interpretation": (
            "The current-task ledger places most time in the longest gaps on the Minecraft render task's guest "
            "CPU, with low-resolution host vCPU accounting corroborating part of the longest interval. It does "
            "not measure Java-only CPU time and does not split user rendering from kernel work on that task."
        ),
    }
    return evidence_output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("source_evidence", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    value = analyze(args.run.resolve(), args.source_evidence.resolve())
    args.output.write_text(json.dumps(value, indent=2) + "\n")
    print(json.dumps(value["gap_timing_ms"], indent=2))
    print(json.dumps(value["longest_gaps"][0], indent=2))


if __name__ == "__main__":
    main()
