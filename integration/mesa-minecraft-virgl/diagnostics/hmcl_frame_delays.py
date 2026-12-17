#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Summarize sampled 854x480 direct sheet completions from one graphics-current.log."""

import argparse
from collections import Counter
import json
from pathlib import Path
import sys

from attribute_scanout import OUTPUT, stats
from attribute_sheet_scanout import DIRECT_FRAME, FRAME_FIELDS, SHEET, numeric_fields


PIXELS = 854 * 480
DIRECT = dict(DIRECT_FRAME, damage_px_sum=PIXELS)


def percentiles(values):
    values = list(values)
    result = stats(values) if values else {}
    return {'count': len(values), 'p50': result.get('median'), 'p95': result.get('p95')}


def summarize(guest):
    records, outputs = [], []
    dropped = 0
    for line in guest.splitlines():
        if line.startswith(('GRAPHICS_LOG_DROPPED', 'GRAPHICS_LOG_LIMIT')):
            dropped += 1
            outputs = [None]  # The interval cannot establish unique output ownership.
        elif line.startswith('VIRGL_OUTPUT'):
            outputs.append(OUTPUT.fullmatch(line))
        elif line.startswith(SHEET):
            frame = numeric_fields(line[len(SHEET):], FRAME_FIELDS | {'resume'})
            records.append((frame, outputs))
            outputs = []

    counts = Counter(row['seq'] for row, _ in records if row)
    rejected, unmatched = Counter(), Counter()
    samples, draws = [], []
    previous, highest = None, 0
    for row, interval in records:
        prior, previous = previous, None
        if not row:
            rejected['malformed'] += 1
            continue
        seq = row['seq']
        if counts[seq] != 1 or seq <= highest:
            rejected['invalid_sequence'] += 1
            highest = max(highest, seq)
            continue
        highest = seq
        span, queue, wall = row['request_span_us'], row['queue_us'], row['wall_us']
        done, compose, direct = row['request_to_frame_done_us'], row['compose_us'], row['direct_api_us']
        # Durations are truncated separately from nanoseconds in sheet_frame_emit_diagnostics.
        if (not row['requests'] or (row['requests'] == 1 and span) or span > queue or
                done - queue - wall not in (0, 1) or compose > wall):
            rejected['invalid_timing'] += 1
            continue
        previous = seq
        if any(row[key] != value for key, value in DIRECT.items()):
            rejected['other_sheet_path'] += 1
            continue
        if direct > compose:
            rejected['outside_nested_timing_filter'] += 1
            continue
        samples.append(row)
        if prior != seq - 1:
            unmatched['missing_consecutive_boundary'] += 1
        elif len(interval) != 1 or not interval[0]:
            unmatched['missing_or_ambiguous_output'] += 1
        elif int(interval[0][1]) != PIXELS:
            unmatched['different_pixels'] += 1
        elif int(interval[0][2]) > direct:
            unmatched['draw_exceeds_direct_api'] += 1
        else:
            draws.append(int(interval[0][2]))

    return {
        'sheet_lines': len(records), 'log_loss_markers': dropped, 'excluded': dict(rejected),
        'direct_frames': len(samples), 'merged_frames': sum(r['requests'] > 1 for r in samples),
        'periodic_samples': sum(r['seq'] % 64 == 0 for r in samples),
        'below_8ms_samples': sum(r['request_to_frame_done_us'] < 8000 for r in samples),
        'first_request_to_done_us': percentiles(r['request_to_frame_done_us'] for r in samples),
        'latest_request_to_done_us': percentiles(r['request_to_frame_done_us'] - r['request_span_us']
                                                  for r in samples),
        'wall_minus_compose_us': percentiles(r['wall_us'] - r['compose_us'] for r in samples),
        'resume': percentiles(r['resume'] for r in samples),
        'direct_api_us': percentiles(r['direct_api_us'] for r in samples),
        'draw_us': percentiles(draws), 'draw_9_to_12_ms': sum(9000 <= d < 12000 for d in draws),
        'unmatched_outputs': dict(unmatched),
        'scope': ('Sheet logs favor slow completions. Below 8 ms from first request, only every 64th sequence '
                  'is logged. These samples cannot establish Minecraft FPS, display latency or window identity. '
                  'Direct API <= compose does not prove nesting. Wall minus compose includes other work '
                  'and can include grouped presentation.'),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', help='graphics-current.log or - for stdin')
    path = parser.parse_args().log
    data = sys.stdin.buffer.read() if path == '-' else Path(path).read_bytes()
    print(json.dumps(summarize(data.decode('utf-8', errors='replace')), indent=2))


if __name__ == '__main__':
    main()
