"""Validate conclusions from bounded, worst-event input samples."""
import unittest

from analyze_input_trace import analyze, distribution


def event(seq, *, source=0, canceled=0, batch_last=None, capture=None, queue=2000, service=1000):
    capture = seq * 92000000 if capture is None else capture
    publish = capture + 1000
    dequeue = publish + queue
    applied = dequeue + 1000
    begin = applied + 1000
    return dict(seq=seq, batch_last=seq if batch_last is None else batch_last, source=source,
                capture_ns=capture, publish_start_ns=publish, dequeue_ns=dequeue,
                applied_ns=applied, service_begin_ns=begin, service_end_ns=begin + service,
                native_begin_ns=begin + 100, native_end_ns=begin + 200,
                attempted=1, status=0, visible=1, canceled=canceled)


def report(number, events, *, pointers=None, keys=0):
    summary = dict(schema=2, report=number, pointers=len(events) if pointers is None else pointers,
                   keys=keys, coalesced=sum(row['seq'] != row['batch_last'] and not row['canceled'] for row in events),
                   canceled=sum(row['canceled'] for row in events), dropped=0, invalid=0, details=len(events),
                   capture_to_service_max_us=max(row['service_end_ns'] - row['capture_ns'] for row in events) // 1000)
    def fields(row):
        return ' '.join(f'{key}={value}' for key, value in row.items())
    return 'INPUT_TRACE ' + fields(summary) + '\n' + ''.join(
        'INPUT_POINTER ' + fields(dict(report=number, **row)) + '\n' for row in events)


class InputTraceAnalysisTests(unittest.TestCase):
    def summary(self, text):
        result = analyze(text)
        self.assertEqual(result['status'], 'PASS', result['errors'])
        self.assertTrue(result['sample_summary']['usable'])
        self.assertFalse(result['complete_log_proven'])
        return result['sample_summary']

    def test_sorts_worst_details_and_compares_consecutive_sequences_across_reports(self):
        summary = self.summary(report(1, [event(3), event(1), event(2)]) + report(2, [event(4)]))
        pairs = summary['capture_intervals']['pairs']
        self.assertEqual([(row['first_seq'], row['second_seq']) for row in pairs], [(1, 2), (2, 3), (3, 4)])
        self.assertEqual(summary['capture_intervals']['rounded_ms_histogram'], {'92': 3})
        self.assertEqual(pairs[-1]['first_report'], 1)
        self.assertEqual(pairs[-1]['second_report'], 2)
        self.assertIn('not IRQ arrival', summary['capture_intervals']['scope'])

    def test_does_not_bridge_omitted_details_or_key_sequences(self):
        summary = self.summary(report(1, [event(1), event(2), event(8), event(9)], pointers=20, keys=1))
        cadence = summary['capture_intervals']
        self.assertEqual([(row['first_seq'], row['second_seq']) for row in cadence['pairs']], [(1, 2), (8, 9)])
        self.assertEqual(cadence['excluded'], {'sequence_gap': 1})

    def test_policy_changes_are_never_counted_as_same_mode_intervals(self):
        first, second = event(1), event(2)
        first['policy'], second['policy'] = 0, 1
        cadence = self.summary(report(1, [first, second]))['capture_intervals']
        self.assertEqual(cadence['pairs'], [])
        self.assertEqual(cadence['excluded'], {'policy_change': 1})

    def test_same_mode_after_an_unobserved_cycle_does_not_pair(self):
        first, second = event(1), event(2)
        first.update(policy=0, epoch=0)
        second.update(policy=0, epoch=2)
        cadence = self.summary(report(1, [first, second]))['capture_intervals']
        self.assertEqual(cadence['pairs'], [])
        self.assertEqual(cadence['excluded'], {'policy_change': 1})

    def test_source_changes_and_canceled_events_break_pairing(self):
        rows = [event(1), event(2, source=1), event(3, source=1, canceled=1), event(4, source=1)]
        cadence = self.summary(report(1, rows))['capture_intervals']
        self.assertEqual(cadence['pairs'], [])
        self.assertEqual(cadence['excluded'], {'source_change': 1, 'canceled': 2})

    def test_coalesced_events_keep_their_original_capture_times(self):
        rows = [event(1, batch_last=2), event(2)]
        cadence = self.summary(report(1, rows))['capture_intervals']
        self.assertEqual(cadence['distribution']['max_ns'], 92000000)
        self.assertEqual(cadence['distribution']['count'], 1)

    def test_reversed_capture_clock_does_not_become_negative_cadence(self):
        cadence = self.summary(report(1, [event(1), event(2, capture=1)]))['capture_intervals']
        self.assertEqual(cadence['pairs'], [])
        self.assertEqual(cadence['excluded'], {'nonincreasing_capture': 1})

    def test_stage_spikes_are_attributed_within_one_event(self):
        rows = [event(1, queue=123000000), event(2, service=200000000)]
        summary = self.summary(report(1, rows))
        worst = summary['worst_events']
        self.assertEqual([row['seq'] for row in worst], [2, 1])
        self.assertEqual([row['largest_segment'] for row in worst], ['cursor_service', 'publish_start_to_dequeue'])
        self.assertEqual(worst[1]['durations_ns']['cursor_service'], 1000)
        self.assertEqual(summary['stages']['native_call']['max_ns'], 100)
        self.assertEqual(summary['stages']['publish_start_to_dequeue']['max_seq'], 1)
        self.assertIn('only this subset', summary['selection'])

    def test_bad_or_lost_records_disable_derived_summaries(self):
        text = report(1, [event(1), event(2)])
        bad_inputs = (text.replace('dropped=0', 'dropped=1'), text.replace('invalid=0', 'invalid=1'),
                      text + 'INPUT_POINTER seq=3\n', text.replace('seq=2', 'seq=1'),
                      '\n'.join(text.splitlines()[:-1]), text.replace('schema=2', 'schema=3'))
        for broken in bad_inputs:
            with self.subTest(text=broken):
                result = analyze(broken)
                self.assertEqual(result['status'], 'INCOMPLETE')
                self.assertFalse(result['sample_summary']['usable'])
                self.assertEqual(result['sample_summary']['stages'], {})
                self.assertEqual(result['sample_summary']['capture_intervals']['pairs'], [])

    def test_distribution_defines_nearest_rank_and_empty_subset(self):
        self.assertEqual(distribution([]), {'count': 0})
        self.assertEqual(distribution([30, 10, 20]),
                         {'count': 3, 'min_ns': 10, 'p50_ns': 20, 'p95_ns': 30, 'max_ns': 30})


if __name__ == '__main__':
    unittest.main()
