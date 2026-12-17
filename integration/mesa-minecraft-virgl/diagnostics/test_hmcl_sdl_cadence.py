# SPDX-License-Identifier: Apache-2.0
"""Offline checks for QEMU SDL completion windows and capture integrity."""

from io import StringIO
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import hmcl_sdl_cadence as cadence


MS = 1_000_000


def events(*markers):
    return StringIO(''.join(json.dumps([name, ms * MS, ms * MS + drift]) + '\n'
                            for name, ms, drift in markers))


def timing(rows, attempted=None):
    count = len(rows) if attempted is None else attempted
    return StringIO(f'SDL_TIMING_V1 pid=42 attempted={count}\nphase,realtime_ns,duration_ns,argument,result\n'
                    + ''.join(f'{op},{start * MS},{duration * MS},0,0\n' for op, start, duration in rows))


class CadenceTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.markers = events(('start', 1, 0), ('titleStart', 100, 0), ('titleEnd', 1100, 500_000),
                              ('worldStart', 1100, 500_000), ('worldEnd', 1200, 500_000),
                              ('hiddenStart', 1201, 500_000), ('hiddenEnd', 1300, 500_000),
                              ('afterSaveStart', 1350, 500_000), ('afterSaveEnd', 1400, 500_000))
        self.rows = [('make_current', 30, 1), ('swap_window', 80, 20), ('swap_window', 249, 1),
                     ('swap_window', 140, 10), ('swap_window', 349, 2), ('swap_window', 1099, 1),
                     ('set_swap_interval', 1301, 0), ('swap_window', 1351, 2), ('make_current', 1420, 2)]
        (self.root / 'events.jsonl').write_text(self.markers.getvalue())
        (self.root / 'timing.csv').write_text(timing(self.rows).getvalue())

    def test_half_open_completion_windows_and_monotonic_duration(self):
        result = cadence.summarize(self.root)
        self.assertEqual(result['clock_offset_span_ns'], 500_000)
        title = result['phases']['title']
        self.assertEqual(title['swaps'], 4)
        self.assertEqual(title['duration_s'], 1.0005)
        self.assertAlmostEqual(title['swaps_per_second'], 4 / 1.0005)
        self.assertEqual(title['interval_ms'], {'median': 100, 'p95': 101, 'p99': 101, 'max': 101})
        self.assertEqual((title['over_50_ms'], title['over_100_ms']), (2, 1))
        self.assertEqual(title['swap_call_ms'], {'median': 6, 'p95': 20})
        self.assertEqual(title['previous_return_to_call_ms'], {'median': 99, 'p95': 99, 'p99': 99, 'max': 99})
        self.assertEqual(title['previous_return_to_call_over_100_ms'], 0)
        self.assertEqual(result['phases']['world']['swaps'], 1)
        self.assertIsNone(result['phases']['world']['interval_ms']['p95'])
        self.assertEqual(result['phases']['hidden']['swaps'], 0)
        self.assertIsNone(result['phases']['hidden']['swap_call_ms']['median'])
        self.assertEqual(result['phases']['afterSave']['swaps'], 1)

    def test_overlapping_swaps_and_delay_before_next_call(self):
        rows = [self.rows[0], ('swap_window', 120, 80), ('swap_window', 130, 1),
                ('swap_window', 301, 1), self.rows[-1]]
        (self.root / 'timing.csv').write_text(timing(rows).getvalue())
        title = cadence.summarize(self.root)['phases']['title']
        self.assertEqual(title['previous_return_to_call_ms']['median'], 50.5)
        self.assertEqual(title['previous_return_to_call_over_100_ms'], 1)

    def test_nearest_rank_and_even_median(self):
        self.assertEqual(cadence.stats_ms([i * MS for i in range(100, 0, -1)], intervals=True),
                         {'median': 50.5, 'p95': 95, 'p99': 99, 'max': 100})

    def test_missing_repeated_reversed_and_unstable_boundaries(self):
        begin, end = ('titleStart', 100, 0), ('titleEnd', 200, 0)
        for seq in [[], [begin], [end], [begin, begin, end], [begin, end, end], [begin, ('titleEnd', 100, 0)],
                    [begin, ('titleEnd', 90, 0)], [begin, ('tick', 150, 1_000_001), end]]:
            with self.subTest(seq=seq), self.assertRaises(ValueError):
                cadence.windows(events(*seq))
        with self.assertRaises(ValueError):
            cadence.windows(StringIO('["bad", true, 1]\n'))

    def test_truncated_malformed_and_uncovered_captures(self):
        for stream in [timing(self.rows, len(self.rows) + 1), timing(self.rows, 1), timing([('unknown', 1, 0)]),
                       timing([('swap_window', 2, -1)]), StringIO('not a trace\n')]:
            with self.subTest(stream=stream), self.assertRaises(ValueError):
                cadence.measurements(stream)
        for rows in [self.rows[2:], self.rows[:-1]]:
            (self.root / 'timing.csv').write_text(timing(rows).getvalue())
            with self.assertRaisesRegex(ValueError, 'outside SDL probe'):
                cadence.summarize(self.root)

    def test_cli_keeps_runs_independent(self):
        output = subprocess.check_output([sys.executable, '-B', cadence.__file__, self.root, self.root], text=True)
        report = json.loads(output)
        self.assertIn('do not measure Minecraft FPS', report['scope'])
        self.assertEqual([run['attempted'] for run in report['runs']], [len(self.rows)] * 2)


if __name__ == '__main__':
    unittest.main()
