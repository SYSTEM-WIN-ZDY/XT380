#!/usr/bin/env python3
"""Validate bounded v22 port-status evidence; sampling does not prove electrical continuity."""
import argparse
import json
from pathlib import Path
import re


def numbers(line):
    return {key: int(value) for key, value in re.findall(r'(\w+)=(-?\d+)(?=\s|$)', line)}


def analyze(text):
    errors, notes, identities, reports, witnesses, workers = [], [], [], [], {}, []
    begin = done = unavailable = pending = None
    previous_last = previous_produced = previous_ns = 0

    def fail(line, reason):
        errors.append({'line': line, 'reason': reason})

    def require(row, names, line):
        if not set(names.split()) <= row.keys():
            fail(line, 'missing fields')
            return False
        if any(value < 0 for value in row.values()):
            fail(line, 'negative counter or timestamp')
            return False
        return True

    for line_no, line in enumerate(text.splitlines(), 1):
        if 'GRAPHICS_LOG_DROPPED' in line or 'GRAPHICS_LOG_LIMIT' in line:
            fail(line_no, 'diagnostic file lost or capped records')
        match = re.search(r'\b(PS2_ID|PS2_PORT_BEGIN|PS2_PORT_WORKER|PS2_PORT_SPAN|PS2_PORT_END|'
                          r'PS2_PORT_DONE|PS2_PORT_UNAVAILABLE|PS2_PORT|PS2_BYTE) ', line)
        if not match:
            continue
        kind, row = match[1], numbers(line)
        if kind == 'PS2_BYTE':
            if require(row, 'seq irq cpu begin_ns end_ns', line_no):
                if row['seq'] in witnesses or row['irq'] not in (1, 12) or row['end_ns'] < row['begin_ns']:
                    fail(line_no, 'invalid or duplicate receive witness')
                witnesses[row['seq']] = row
            continue
        if kind == 'PS2_ID':
            if not require(row, 'schema error query_error enabled recovered id synaptics before_valid '
                           'identify_valid modes_valid capabilities_valid configured_valid retries keys keys_lost '
                           'discarded_aux step boot_safe', line_no):
                continue
            for name in ('before', 'identify', 'modes', 'capabilities', 'configured'):
                value = re.search(r'\b' + name + r'=(\d+),(\d+),(\d+)(?=\s|$)', line)
                if value is None or max(map(int, value.groups())) > 255:
                    fail(line_no, 'missing or invalid identity bytes')
                else:
                    row[name] = list(map(int, value.groups()))
            flags = ['enabled', 'recovered', 'synaptics', 'boot_safe', 'before_valid', 'identify_valid',
                     'modes_valid', 'capabilities_valid', 'configured_valid']
            if row['schema'] != 1 or row['id'] > 255 or max(row[f] for f in flags) > 1 or identities:
                fail(line_no, 'invalid or repeated boot identity')
            if row['synaptics'] and (not row['identify_valid'] or row.get('identify', [0, 0])[1] != 0x47):
                fail(line_no, 'unsupported Synaptics identification')
            if row['keys_lost']:
                fail(line_no, 'boot keyboard preservation overflow')
            identities.append(row)
            continue
        if kind == 'PS2_PORT_BEGIN':
            if require(row, 'schema ns duration_ns workers_max', line_no):
                if row['schema'] != 1 or begin or reports or not row['duration_ns'] or row['workers_max'] != 4:
                    fail(line_no, 'invalid or duplicated observer start')
                begin = row
            continue
        if kind == 'PS2_PORT_WORKER':
            if require(row, 'slot cpu irq_cpu', line_no):
                if not begin or not 1 <= row['slot'] <= 4 or any(w['slot'] == row['slot'] for w in workers):
                    fail(line_no, 'invalid or repeated worker placement')
                workers.append(row)
            continue
        if kind == 'PS2_PORT_UNAVAILABLE':
            if require(row, 'schema ns', line_no):
                if not begin or unavailable or done or reports or row['schema'] != 1:
                    fail(line_no, 'conflicting unavailable observer')
                unavailable = row
            continue
        if kind == 'PS2_PORT_DONE':
            if require(row, 'schema ns produced reports observer_begin_ns observer_end_ns last_sample_ns', line_no):
                if not begin or done or unavailable or pending or row['schema'] != 1 or \
                        row['reports'] != len(reports) or row['ns'] < previous_ns or \
                        row['produced'] != previous_last or (reports and row['last_sample_ns'] != reports[-1]['summary']['last_ns']) or row['observer_begin_ns'] > row['last_sample_ns'] or \
                        row['last_sample_ns'] > row['observer_end_ns'] or row['observer_end_ns'] > row['ns']:
                    fail(line_no, 'invalid or incomplete observer completion')
                done = row
            continue
        if kind == 'PS2_PORT':
            if pending:
                fail(line_no, 'previous port report has no end marker')
            pending = None
            names = ('schema report ns first last produced samples valid empty aux keys unknown errors gap_max_ns '
                     'read_max_ns covered_ns unobserved_ns invalid_clock lost details cpu irq_cpu '
                     'coverage_limit_ns read_limit_ns busy raced same_cpu costly first_ns last_ns prior_end_ns read_total_ns')
            if not require(row, names, line_no):
                continue
            if not begin or done or unavailable or row['schema'] != 1 or row['report'] != len(reports) + 1:
                fail(line_no, 'port report outside a live observer or report sequence')
            if not row['samples'] or row['first'] != previous_last + 1 or row['first'] > row['last'] or \
                    row['last'] - row['first'] + 1 != row['samples'] or row['last'] > row['produced'] or \
                    row['produced'] < previous_produced or row['lost']:
                fail(line_no, 'lost or inconsistent port sample sequence')
            if row['valid'] + row['unknown'] != row['samples'] or \
                    row['empty'] + row['aux'] + row['keys'] != row['valid'] or \
                    row['details'] != sum(bool(row[name]) for name in ('empty', 'aux', 'keys')) or \
                    any(row[name] > row['unknown'] for name in ('errors', 'busy', 'raced', 'same_cpu', 'costly')):
                fail(line_no, 'inconsistent port observation counts')
            if row['invalid_clock'] or row['coverage_limit_ns'] != 10000000 or row['read_limit_ns'] != 250000 or \
                    row['ns'] < previous_ns or (begin and row['ns'] < begin['ns']):
                fail(line_no, 'invalid port clock or coverage bounds')
            if row['first_ns'] > row['last_ns'] or row['last_ns'] > row['ns'] or \
                    row['prior_end_ns'] > row['first_ns'] or \
                    row['covered_ns'] + row['unobserved_ns'] + row['read_total_ns'] != row['last_ns'] - row['prior_end_ns'] or \
                    (reports and row['prior_end_ns'] != reports[-1]['summary']['last_ns']):
                fail(line_no, 'observation time accounting or report boundary mismatch')
            pending = {'summary': row, 'spans': [], 'complete': False, 'previous_last': previous_last}
            reports.append(pending)
            previous_last, previous_produced, previous_ns = row['last'], row['produced'], row['ns']
            continue
        if not pending or row.get('report') != pending['summary']['report']:
            fail(line_no, 'record outside its port report')
            continue
        summary = pending['summary']
        if kind == 'PS2_PORT_SPAN':
            if not require(row, 'report kind first last begin_ns end_ns epoch irq12_reads rx_seq rx_ns '
                           'cpu irq_cpu samples', line_no):
                continue
            if row['kind'] not in (1, 2, 3) or any(s['kind'] == row['kind'] for s in pending['spans']):
                fail(line_no, 'invalid or duplicated span kind')
            if not row['samples'] or row['last'] - row['first'] + 1 != row['samples'] or \
                    row['first'] < max(1, pending['previous_last']) or row['last'] > summary['last'] or \
                    row['end_ns'] < row['begin_ns'] or row['end_ns'] > summary['last_ns'] or \
                    row['begin_ns'] < row['rx_ns'] or row['cpu'] == row['irq_cpu'] or \
                    row['irq_cpu'] == 0xffffffff or row['epoch'] % 2:
                fail(line_no, 'invalid span identities, clock, epoch or CPU')
            if row['end_ns'] - row['begin_ns'] > (row['samples'] - 1) * summary['coverage_limit_ns'] + \
                    row['samples'] * summary['read_limit_ns']:
                fail(line_no, 'span crosses an unobserved scheduling gap')
            if row['kind'] in (1, 2, 3):
                count = summary[('empty', 'aux', 'keys')[row['kind'] - 1]]
                if not count or row['samples'] > count + 1:
                    fail(line_no, 'span sample count exceeds report count')
            pending['spans'].append(row)
        elif kind == 'PS2_PORT_END':
            if require(row, 'report details lost', line_no):
                if row['details'] != summary['details'] or len(pending['spans']) != row['details'] or \
                        row['lost'] != summary['lost']:
                    fail(line_no, 'incomplete port report')
                pending['complete'] = True
                pending = None

    if pending:
        fail(0, 'truncated final port report')
    if not identities:
        fail(0, 'missing boot identity')
    if not begin:
        fail(0, 'missing observer start')
    if not reports and not unavailable:
        fail(0, 'no port observation reports')

    correlations, sustained = [], {'empty': [], 'aux_pending': [], 'keyboard_pending': []}
    for report in reports:
        for span in report['spans']:
            witness = witnesses.get(span['rx_seq'])
            if witness:
                if witness['irq'] != 12 or witness['cpu'] != span['irq_cpu'] or \
                        witness['begin_ns'] != span['rx_ns']:
                    fail(0, 'port span to IRQ witness correlation mismatch')
                else:
                    correlations.append({'report': span['report'], 'sample_first': span['first'],
                                         'irq_sequence': span['rx_seq'], 'kind': span['kind']})
            duration = span['end_ns'] - span['begin_ns']
            if report['complete'] and span['samples'] >= 3 and duration >= 20000000:
                sustained[('empty', 'aux_pending', 'keyboard_pending')[span['kind'] - 1]].append(span)

    if not done and not unavailable:
        notes.append('No session completion marker: complete reports describe a prefix only; tail is unknown.')
    if unavailable:
        notes.append('No independent observer: no device-versus-IRQ conclusion is supported.')
    notes.append('Empty means OBF was clear at bounded sample points; it does not exclude transitions between samples.')
    notes.append('Only the longest span of each kind per report is retained; these are witnesses, not a full distribution.')
    if sustained['aux_pending']:
        direction = 'investigate IRQ service/routing or CPU interrupt masking; AUX pending was repeatedly observed'
    elif sustained['empty']:
        direction = 'investigate device/controller delivery; repeated empty samples alone do not prove its cause'
    else:
        direction = 'insufficient observed span coverage'
    totals = {name: sum(r['summary'][name] for r in reports)
              for name in ('samples', 'valid', 'empty', 'aux', 'keys', 'unknown', 'lost', 'covered_ns', 'unobserved_ns')}
    return {'schema': 1, 'status': 'FAIL' if errors else 'UNAVAILABLE' if unavailable else 'PASS' if done else 'PARTIAL',
            'errors': errors, 'notes': notes, 'session_complete': done is not None, 'boot': identities,
            'observer_begin': begin, 'observer_done': done, 'observer_unavailable': unavailable,
            'tail_unobserved_ns': done['observer_end_ns'] - done['last_sample_ns'] if done else None,
            'totals': totals, 'reports': reports, 'irq_correlations': correlations, 'sustained_spans': sustained,
            'investigation_direction': direction if not errors and not unavailable else 'invalid or unavailable evidence'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--json', type=Path)
    args = parser.parse_args()
    result = analyze(args.log.read_text(encoding='utf-8-sig', errors='replace'))
    output = json.dumps(result, ensure_ascii=False, indent=2) + '\n'
    if args.json:
        args.json.write_text(output, encoding='utf-8')
    else:
        print(output, end='')
    return 0 if result['status'] == 'PASS' else 2


if __name__ == '__main__':
    raise SystemExit(main())
