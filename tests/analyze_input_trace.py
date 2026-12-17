#!/usr/bin/env python3
"""Read same-event input diagnostics; never subtract unrelated stage maxima."""
import argparse
import json
from pathlib import Path
import re


STAGES = ('capture_to_publish_start', 'publish_start_to_dequeue', 'dispatch',
          'applied_to_cursor_service', 'cursor_service')


def distribution(values):
    """Nearest-rank summaries of the supplied subset, never a population estimate."""
    values = sorted(values)
    if not values:
        return {'count': 0}
    return {'count': len(values), 'min_ns': values[0],
            'p50_ns': values[(len(values) * 50 + 99) // 100 - 1],
            'p95_ns': values[(len(values) * 95 + 99) // 100 - 1], 'max_ns': values[-1]}


def summarize_events(events, valid):
    result = {
        'usable': valid,
        'selection': 'Up to four worst capture-to-service events per report; quantiles describe only this subset.',
        'stages': {}, 'worst_events': [],
        'capture_intervals': {
            'scope': 'Post-decode capture timestamps for adjacent global sequences from the same source only; '
                     'not IRQ arrival, device sampling rate, or proof of continuous physical movement.',
            'pairs': [], 'excluded': {}, 'rounded_ms_histogram': {}, 'distribution': {'count': 0},
        },
    }
    # A parse/loss error can hide an intervening event or split a report. Keep
    # the original rows for inspection but refuse a derived cadence conclusion.
    if not valid:
        return result
    for stage in (*STAGES, 'capture_to_service_end', 'native_call'):
        samples = [row for row in events if stage in row['durations_ns']]
        stats = distribution(row['durations_ns'][stage] for row in samples)
        if samples:
            worst = max(samples, key=lambda row: row['durations_ns'][stage])
            stats.update(max_seq=worst['seq'], max_report=worst['report'])
        result['stages'][stage] = stats
    for row in sorted(events, key=lambda row: row['durations_ns']['capture_to_service_end'], reverse=True)[:10]:
        result['worst_events'].append({
            'seq': row['seq'], 'report': row['report'], 'source': row['source'],
            'canceled': row['canceled'], 'coalesced': row['coalesced'],
            'largest_segment': max(STAGES, key=lambda stage: row['durations_ns'][stage]),
            'durations_ns': row['durations_ns'],
        })
    cadence = result['capture_intervals']
    ordered = sorted(events, key=lambda row: row['seq'])
    for first, second in zip(ordered, ordered[1:]):
        reason = None
        if second['seq'] != first['seq'] + 1:
            reason = 'sequence_gap'
        elif first['source'] != second['source']:
            reason = 'source_change'
        elif first.get('policy') != second.get('policy') or first.get('epoch') != second.get('epoch'):
            reason = 'policy_change'
        elif first['canceled'] or second['canceled']:
            reason = 'canceled'
        elif second['capture_ns'] <= first['capture_ns']:
            reason = 'nonincreasing_capture'
        if reason:
            cadence['excluded'][reason] = cadence['excluded'].get(reason, 0) + 1
            continue
        elapsed = second['capture_ns'] - first['capture_ns']
        cadence['pairs'].append({
            'first_seq': first['seq'], 'second_seq': second['seq'], 'source': first['source'],
            'first_report': first['report'], 'second_report': second['report'], 'elapsed_ns': elapsed,
        })
        bucket = str((elapsed + 500000) // 1000000)
        cadence['rounded_ms_histogram'][bucket] = cadence['rounded_ms_histogram'].get(bucket, 0) + 1
    cadence['distribution'] = distribution(pair['elapsed_ns'] for pair in cadence['pairs'])
    return result


def analyze(text):
    intervals, events, errors = [], [], []
    seen = set()
    next_report = 1
    pending_report = None
    for number, line in enumerate(text.splitlines(), 1):
        if 'INPUT_TRACE ' not in line and 'INPUT_POINTER ' not in line:
            continue
        row = {key: int(value) for key, value in re.findall(r'(\w+)=(-?\d+)', line)}
        if 'INPUT_TRACE ' in line:
            if pending_report is not None and pending_report['seen'] != pending_report['summary']['details']:
                errors.append({'line': number, 'reason': 'report detail count mismatch'})
            pending_report = None
            required = {'schema', 'report', 'pointers', 'keys', 'coalesced', 'canceled', 'dropped', 'invalid',
                        'details', 'capture_to_service_max_us'}
            if not required <= row.keys() or row['schema'] != 2:
                errors.append({'line': number, 'reason': 'unknown or incomplete summary'})
            else:
                counts = (row['report'], row['pointers'], row['keys'], row['coalesced'], row['canceled'],
                          row['dropped'], row['invalid'], row['details'], row['capture_to_service_max_us'])
                if any(value < 0 for value in counts) or row['report'] != next_report or row['details'] > 4 or \
                        row['details'] > row['pointers'] or row['coalesced'] + row['canceled'] > row['pointers'] or \
                        (row['invalid'] == 0 and row['details'] != min(4, row['pointers'])):
                    errors.append({'line': number, 'reason': 'invalid report sequence or summary counts'})
                next_report = row['report'] + 1
                intervals.append(row)
                pending_report = {'summary': row, 'seen': 0, 'latencies_ns': []}
                if row['details'] == 0:
                    pending_report = None
            continue
        required = {'seq', 'batch_last', 'source', 'capture_ns', 'publish_start_ns', 'dequeue_ns',
                    'applied_ns', 'service_begin_ns', 'service_end_ns', 'native_begin_ns', 'native_end_ns',
                    'attempted', 'status', 'visible', 'canceled', 'report'}
        if not required <= row.keys():
            errors.append({'line': number, 'reason': 'incomplete event'})
            continue
        if pending_report is None or row['report'] != pending_report['summary']['report'] or \
                pending_report['seen'] >= pending_report['summary']['details']:
            errors.append({'line': number, 'reason': 'event does not match a report detail slot'})
            continue
        stamps = [row[key] for key in ('capture_ns', 'publish_start_ns', 'dequeue_ns', 'applied_ns',
                                      'service_begin_ns', 'service_end_ns')]
        if (any(value < 0 for key, value in row.items() if key != 'status') or
                not stamps[0] or stamps != sorted(stamps) or
                row['seq'] == 0 or row['batch_last'] == 0 or row['seq'] > row['batch_last'] or
                row['source'] not in (0, 1) or row['attempted'] not in (0, 1) or
                row['visible'] not in (0, 1) or row['canceled'] not in (0, 1) or row['seq'] in seen):
            errors.append({'line': number, 'reason': 'invalid order or duplicate event'})
            continue
        seen.add(row['seq'])
        if row['attempted']:
            if not row['service_begin_ns'] <= row['native_begin_ns'] <= row['native_end_ns'] <= row['service_end_ns']:
                errors.append({'line': number, 'reason': 'native call outside the event service interval'})
                continue
        elif row['native_begin_ns'] or row['native_end_ns']:
            errors.append({'line': number, 'reason': 'unattempted native call has stale timestamps'})
            continue
        row['coalesced'] = row['seq'] != row['batch_last']
        if row['canceled'] and row['coalesced']:
            row['coalesced'] = False
        row['durations_ns'] = {
            'capture_to_publish_start': stamps[1] - stamps[0],
            'publish_start_to_dequeue': stamps[2] - stamps[1],
            'dispatch': stamps[3] - stamps[2],
            'applied_to_cursor_service': stamps[4] - stamps[3],
            'cursor_service': stamps[5] - stamps[4],
            'capture_to_service_end': stamps[5] - stamps[0],
        }
        if row['attempted']:
            row['durations_ns']['native_call'] = row['native_end_ns'] - row['native_begin_ns']
        pending_report['seen'] += 1
        pending_report['latencies_ns'].append(row['durations_ns']['capture_to_service_end'])
        events.append(row)
        if pending_report['seen'] == pending_report['summary']['details']:
            expected_max = pending_report['summary']['capture_to_service_max_us']
            observed_max = max(pending_report['latencies_ns']) // 1000
            if expected_max != observed_max:
                errors.append({'line': number, 'reason': 'summary maximum does not match its detail rows'})
            pending_report = None
    if pending_report is not None and pending_report['seen'] != pending_report['summary']['details']:
        errors.append({'line': len(text.splitlines()), 'reason': 'report ended before all detail rows'})
    dropped = sum(row['dropped'] for row in intervals)
    invalid = sum(row['invalid'] for row in intervals)
    valid = bool(intervals and events and not errors and not dropped and not invalid)
    return {
        'status': 'PASS' if valid else 'INCOMPLETE',
        'scope': 'bounded worst-event samples; service ends after cursor refresh is requested, not physical scanout',
        'complete_log_proven': False,
        'eof_note': 'No end-of-capture marker exists. A log ending after a complete report/detail boundary may still be truncated.',
        'pointer_reports': sum(row['pointers'] for row in intervals),
        'key_reports': sum(row['keys'] for row in intervals),
        'diagnostic_records_dropped': dropped, 'invalid_records': invalid,
        'intervals': intervals, 'events': events, 'errors': errors,
        'sample_summary': summarize_events(events, valid),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    result = analyze(args.log.read_text(errors='replace'))
    text = json.dumps(result, indent=2) + '\n'
    if args.output:
        args.output.write_text(text)
    else:
        print(text, end='')
    raise SystemExit(0 if result['status'] == 'PASS' else 1)


if __name__ == '__main__':
    main()
