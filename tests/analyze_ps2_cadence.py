#!/usr/bin/env python3
"""Validate v21 reception/A-B evidence. PASS means consistent evidence, not a smooth pointer."""
import argparse
import json
from pathlib import Path
import re

from analyze_input_trace import analyze as analyze_input


def fields(line):
    return {key: int(value) for key, value in re.findall(r'(\w+)=(-?\d+)(?=\s|$)', line)}


def analyze(text):
    errors, reports, phases, callbacks, witnesses = [], [], [], [], {}
    pending = None

    def error(number, reason):
        errors.append({'line': number, 'reason': reason})

    def required(row, names, number):
        if not set(names.split()) <= row.keys():
            error(number, 'missing fields')
            return False
        if any(value < 0 for value in row.values()):
            error(number, 'negative counter or timestamp')
            return False
        return True

    for number, line in enumerate(text.splitlines(), 1):
        if 'GRAPHICS_LOG_DROPPED' in line or 'GRAPHICS_LOG_LIMIT' in line:
            error(number, 'diagnostic file lost or capped records')
        match = re.search(r'\b(PS2_RX_END|PS2_RX|PS2_HIST|PS2_BYTE|INPUT_AB|GPU_CALLBACK) ', line)
        if not match:
            continue
        kind, row = match[1], fields(line)
        if kind == 'INPUT_AB':
            if required(row, 'schema phase requested ns', number):
                if row['schema'] != 1 or row['phase'] != len(phases) or row['phase'] > 4 or \
                        row['requested'] != int(row['phase'] in (1, 3)) or \
                        (phases and row['ns'] < phases[-1]['ns']):
                    error(number, 'invalid or missing A-B phase')
                phases.append(row)
            continue
        if kind == 'GPU_CALLBACK':
            if required(row, 'schema ns phase requested applied policy fence polls submits poll_max_ns '
                        'submit_max_ns lost invalid', number):
                if row['schema'] != 1 or max(row['requested'], row['applied'], row['policy']) > 1 or \
                        row['lost'] or row['invalid']:
                    error(number, 'invalid or lost callback measurement')
                callbacks.append(row)
            continue
        if kind == 'PS2_RX':
            if pending is not None:
                error(number, 'previous reception report has no end marker')
            pending = None
            if not required(row, 'schema report first last produced irq1 irq12 aux empty wrong errors rejected packets '
                            'byte_gap_max_ns packet_gap_max_ns handler_max_ns lost invalid details', number):
                continue
            total = row['irq1'] + row['irq12']
            if row['schema'] != 1 or row['report'] != len(reports) + 1 or row['details'] > min(8, total) or \
                    row['packets'] > row['irq12'] or row['aux'] > total or row['first'] > row['last'] or \
                    row['last'] > row['produced'] or row['lost'] or row['invalid']:
                error(number, 'invalid, missing or lost reception records')
            pending = {'summary': row, 'histograms': {}, 'witnesses': [], 'complete': False}
            reports.append(pending)
            continue
        if pending is None or row.get('report') != pending['summary']['report']:
            error(number, 'record outside its reception report')
            continue
        if kind == 'PS2_HIST':
            if not required(row, 'report policy bytes packets', number):
                continue
            hist = {}
            for name in ('byte', 'packet'):
                values = re.search(r'\b' + name + r'=([0-9]+(?:,[0-9]+){5})(?=\s|$)', line)
                if not values:
                    error(number, 'invalid interval histogram')
                    break
                hist[name] = list(map(int, values[1].split(',')))
            else:
                if row['policy'] > 1 or row['policy'] in pending['histograms'] or \
                        sum(hist['byte']) > row['bytes'] or sum(hist['packet']) > row['packets'] or \
                        'unit=ns limits=1000000,10000000,30000000,60000000,100000000 ' not in line:
                    error(number, 'invalid or duplicated histogram policy/counts/units')
                pending['histograms'][row['policy']] = {**row, **hist}
            continue
        if kind == 'PS2_BYTE':
            if not required(row, 'seq irq cpu status byte phase next complete input_seq policy epoch begin_ns end_ns '
                            'begin_tsc end_tsc vmware prior_seq prior_ns prior_tsc prior_cpu prior_policy prior_epoch gap_kind gap_ns', number):
                continue
            if row['seq'] in witnesses or row['irq'] not in (1, 12) or max(row['status'], row['byte']) > 255 or \
                    max(row['complete'], row['policy'], row['vmware'], row['prior_policy']) > 1 or \
                    max(row['phase'], row['next']) > 4 or row['end_ns'] < row['begin_ns'] or \
                    row['end_tsc'] < row['begin_tsc'] or \
                    not (pending['summary']['first'] <= row['seq'] <= pending['summary']['last']):
                error(number, 'invalid or duplicate byte witness')
            if row['status'] & 0x21 != 0x21 and row['byte']:
                error(number, 'non-AUX byte was not redacted')
            if row['input_seq'] and not row['complete']:
                error(number, 'input identity on an incomplete packet')
            if row['gap_kind']:
                if row['gap_kind'] not in (1, 2) or not (0 < row['prior_seq'] < row['seq']) or \
                        row['cpu'] != row['prior_cpu'] or row['policy'] != row['prior_policy'] or \
                        row['epoch'] != row['prior_epoch'] or \
                        row['begin_ns'] <= row['prior_ns'] or row['begin_tsc'] <= row['prior_tsc'] or \
                        row['gap_ns'] != row['begin_ns'] - row['prior_ns'] or \
                        (row['gap_kind'] == 1 and row['seq'] != row['prior_seq'] + 1) or \
                        (row['gap_kind'] == 2 and not row['complete']):
                    error(number, 'invalid gap witness identity, clock or policy boundary')
            elif row['prior_seq'] or row['gap_ns']:
                error(number, 'unpaired sample contains a derived gap')
            witnesses[row['seq']] = row
            pending['witnesses'].append(row)
            continue
        if kind == 'PS2_RX_END':
            if required(row, 'report details lost', number):
                summary = pending['summary']
                hist = pending['histograms']
                if row['details'] != summary['details'] or len(pending['witnesses']) != row['details'] or \
                        row['lost'] != summary['lost'] or set(hist) != {0, 1}:
                    error(number, 'incomplete reception report')
                elif sum(h['bytes'] for h in hist.values()) != summary['aux'] or \
                        sum(h['packets'] for h in hist.values()) != summary['packets']:
                    error(number, 'policy totals disagree with reception counts')
                pending['complete'] = True
                pending = None
    if pending is not None:
        error(0, 'truncated final reception report')
    if not reports:
        error(0, 'no reception reports')
    pointer = analyze_input(text)
    if pointer['status'] != 'PASS':
        error(0, 'input-event trace is missing, lost or malformed')
    correlated = []
    for line in text.splitlines():
        if 'INPUT_POINTER ' not in line:
            continue
        row = fields(line)
        if not {'irq_seq', 'irq_ns', 'policy', 'epoch'} <= row.keys():
            error(0, 'input pointer has no IRQ/policy identity')
            continue
        witness = witnesses.get(row['irq_seq'])
        if witness:
            if not witness['complete'] or witness['input_seq'] != row.get('seq') or \
                    witness['begin_ns'] != row['irq_ns'] or witness['policy'] != row['policy'] or \
                    witness['epoch'] != row['epoch'] or \
                    not (witness['begin_ns'] <= row['capture_ns'] <= witness['end_ns']):
                error(0, 'IRQ to input-event correlation mismatch')
            else:
                correlated.append({'irq_seq': row['irq_seq'], 'input_seq': row['seq'], 'policy': row['policy'],
                                   'irq_to_capture_ns': row['capture_ns'] - row['irq_ns']})
    policies = {}
    for p in (0, 1):
        data = [report['histograms'][p] for report in reports if p in report['histograms']]
        work = [row for row in callbacks if row['policy'] == p]
        policies[str(p)] = {
            'aux_bytes': sum(row['bytes'] for row in data), 'packets': sum(row['packets'] for row in data),
            'byte_interval_bins': [sum(row['byte'][i] for row in data) for i in range(6)],
            'packet_interval_bins': [sum(row['packet'][i] for row in data) for i in range(6)],
            'polls': sum(row['polls'] for row in work), 'submits': sum(row['submits'] for row in work),
            'poll_max_ns': max((row['poll_max_ns'] for row in work), default=0),
            'submit_max_ns': max((row['submit_max_ns'] for row in work), default=0),
        }
    valid = not errors
    return {
        'status': 'PASS' if valid else 'INCOMPLETE', 'errors': errors, 'integrity_only': True,
        'complete_log_proven': False, 'reception_reports': len(reports), 'phases': phases,
        'ab_comparison_ready': valid and len(phases) == 5 and all(
            row['packets'] and row['polls'] and row['submits'] for row in policies.values()),
        'policies': policies if valid else {}, 'correlations': correlated if valid else [],
        'input_trace': pointer,
        'limits': [
            'IRQ handler entry is software reception time, not physical device sampling rate.',
            'Packet intervals may include pauses in physical movement. Gap details are selected witnesses.',
            'Policy is latched per mixed batch; requested mode need not yet be applied.',
            'Submit/poll scopes may be nested; their durations must not be added.',
            'Raw TSC is uncalibrated ticks and cannot independently establish a nanosecond duration.',
        ],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--json', type=Path)
    args = parser.parse_args()
    result = analyze(args.log.read_text(errors='replace'))
    output = json.dumps(result, ensure_ascii=False, indent=2) + '\n'
    if args.json:
        args.json.write_text(output)
    else:
        print(output, end='')
    raise SystemExit(0 if result['status'] == 'PASS' else 1)


if __name__ == '__main__':
    main()
