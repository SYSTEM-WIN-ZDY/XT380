# SPDX-License-Identifier: Apache-2.0
"""Join the VirGL copy packets with QEMU's command and completion events."""
from collections import Counter
from datetime import datetime
import gzip
import json
import math
from pathlib import Path
import re
import statistics
import sys


EVENT = re.compile(r"(\S+) (virtio_gpu_\w+) (.*)")
SHAPE = re.compile(r"res (\S+), fmt \S+, w (\d+), h (\d+), d (\d+)")
CONTEXT_RESOURCE = re.compile(r"ctx (\S+), res (\S+)")
SUBMIT = re.compile(r"ctx (\S+), size (\d+)")
FENCE = re.compile(r"fence (\S+), type (\S+)")
SIZE = (854, 480)


def timestamp_ns(value):
    stamp = datetime.fromisoformat(value)
    return int(stamp.timestamp()) * 10**9 + stamp.microsecond * 1000


def distribution(values):
    ordered = sorted(values)
    if not ordered:
        return None
    return {"count": len(ordered), "p50_ms": round(statistics.median(ordered), 3),
            **{f"p{pct}_ms": round(ordered[math.ceil(len(ordered) * pct / 100) - 1], 3)
               for pct in (95, 99)}, "maximum_ms": round(ordered[-1], 3)}


def timeline(path, start, end):
    with (path.parent / "virgl-capture-packets.log").open() as stream:
        packets = [tuple(map(int, line.split())) for line in stream]
    assert packets and all(len(packet) == 5 and packet[-1] == 0 for packet in packets)
    assert all(a[0] <= b[0] for a, b in zip(packets, packets[1:]))
    shapes, contexts, bound = {}, {}, set()
    copy_fences, binding_fences = {}, {}
    copies, bindings, retired = [], [], set()
    submit = association = None
    index = 0
    trace = path.open() if path.exists() else gzip.open(path.with_suffix(".trace.gz"), "rt")
    with trace:
        for line in trace:
            row = EVENT.fullmatch(line.rstrip("\n"))
            if not row:
                continue
            stamp, event, args = row.groups()
            now = timestamp_ns(stamp)
            if event == "virtio_gpu_cmd_res_create_3d":
                resource, width, height, _ = SHAPE.fullmatch(args).groups()
                shapes[int(resource, 16)] = (int(width), int(height))
            elif event in ("virtio_gpu_cmd_ctx_res_attach", "virtio_gpu_cmd_ctx_res_detach"):
                context, resource = (int(value, 16) for value in CONTEXT_RESOURCE.fullmatch(args).groups())
                if event.endswith("attach"):
                    contexts.setdefault(resource, context)
                association = (now, context, resource, event.endswith("attach"))
            elif event == "virtio_gpu_cmd_res_unref":
                resource = int(args.split()[-1], 16)
                assert resource not in bound, ("unref while still bound for capture", resource)
                retired.add(resource)
            elif event == "virtio_gpu_cmd_ctx_submit":
                ctx, size = SUBMIT.fullmatch(args).groups()
                assert submit is None
                submit = (now, int(ctx, 16), int(size))
            elif event == "virtio_gpu_fence_ctrl":
                fence, kind = FENCE.fullmatch(args).groups()
                if kind in ("0x202", "0x203"):
                    began, context, resource, attach = association
                    assert attach == (kind == "0x202")
                    if context == 1 and contexts.get(resource, 0) > 2 and shapes.get(resource) == SIZE:
                        binding_fences[fence] = (began, resource, attach)
                    association = None
                if kind == "0x207":
                    began, context, size = submit
                    if context == 1 and size in (56, 88) and index < len(packets):
                        stamp_ns, source, target, byte_count, _ = packets[index]
                        if stamp_ns < now + 1000:
                            index += 1
                            assert began <= stamp_ns and byte_count == size
                            if contexts.get(source, 0) > 2 and shapes.get(source) == SIZE:
                                assert source in bound and source != target
                                copy_fences[fence] = (began, source)
                    submit = None
            elif event == "virtio_gpu_fence_resp":
                fence = args.split()[-1]
                if fence in copy_fences:
                    began, source = copy_fences.pop(fence)
                    copies.append((began, now, source))
                if fence in binding_fences:
                    began, source, attach = binding_fences.pop(fence)
                    if attach:
                        assert source not in bound
                        bound.add(source)
                    else:
                        bound.remove(source)
                    bindings.append((began, now, source, attach))

    assert index == len(packets), (index, len(packets))
    assert not copy_fences and not binding_fences
    sampled = [(began, done, source) for began, done, source in copies if start <= done < end]
    sources = {source for _, _, source in sampled}
    assert sampled and all(source in retired for source in sources)
    rendering_contexts = {contexts[source] for source in sources}
    assert len(rendering_contexts) == 1
    # The ordinary desktop can capture other windows during startup and exit.
    # Attribute only the fixed-size game's actual copy packets in the sample.
    count = Counter(source for _, _, source in sampled)
    gaps = [(b[1] - a[1]) / 1e6 for a, b in zip(sampled, sampled[1:])]
    assert gaps and min(gaps) > 0
    longest = gaps.index(max(gaps))
    phase_bindings = [(began, done, source, attach) for began, done, source, attach in bindings
                      if source in sources and start <= began < end]
    runtime_bindings = [(source, attach) for _, _, source, attach in bindings if source in sources]
    return {
        "window_seconds": (end - start) / 1e9,
        "snapshot_replies_per_second": round(len(sampled) * 1e9 / (end - start), 3),
        "snapshot_gaps": distribution(gaps),
        "longest_copy_gap_ns": [sampled[longest][1], sampled[longest + 1][1]],
        "completed_copy_fences": len(sampled),
        "matched_private_copy_packets": index,
        "copy_request_to_reply_ms": distribution([(done - began) / 1e6 for began, done, _ in sampled]),
        "game_context": hex(rendering_contexts.pop()),
        "copies_by_source": {hex(source): frames for source, frames in sorted(count.items())},
        "steady_source_attaches": sum(attach for _, _, _, attach in phase_bindings),
        "steady_source_detaches": sum(not attach for _, _, _, attach in phase_bindings),
        "run_attaches_to_sampled_sources": sum(attach for _, attach in runtime_bindings),
        "run_detaches_from_sampled_sources": sum(not attach for _, attach in runtime_bindings),
        "all_sampled_resources_retired": True,
    }


if __name__ == "__main__":
    work = Path(sys.argv[1])
    measure = json.loads((work / "measurement.json").read_text())
    assert measure["eligible"]
    report = timeline(work / "virtio-resource.trace", measure["start_ns"], measure["end_ns"])
    (work / "capture-binding-observation.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
