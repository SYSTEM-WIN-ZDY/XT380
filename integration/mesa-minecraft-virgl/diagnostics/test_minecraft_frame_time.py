# SPDX-License-Identifier: Apache-2.0
"""Verify that a retry uses only complete frames from the qualified sample."""

from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from minecraft_frame_time import FRAME, HEADER, LEDGER, MAGIC, guest_clock, summarize


MS = 1_000_000
SECOND = 1000 * MS


class FrameTimeTest(unittest.TestCase):
    def setUp(self):
        scratch = TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.run_dir = Path(scratch.name)
        self.ledger = self.run_dir / Path(LEDGER).name
        (self.run_dir / 'desktop-client.log').write_text(
            'MINECRAFT_CLIENT17_START version=1.20.4 platform=wayland demo=true pid=4\n')
        self.measurement = {
            'eligible': True,
            'frame_time_window': {
                'start_monotonic_ns': 200 * SECOND,
                'end_monotonic_ns': 260 * SECOND,
                'before': {'guest_ns': 100 * SECOND, 'before_ns': 200 * SECOND,
                           'after_ns': 200 * SECOND + MS},
                'after': {'guest_ns': 160 * SECOND, 'before_ns': 260 * SECOND - MS,
                          'after_ns': 260 * SECOND},
            },
        }
        # Slow frames in the first attempt, a gap between attempts, then 50 ms
        # frames throughout the qualifying retry. Strictly exclude boundaries.
        stamps = [i * SECOND for i in range(1, 62)] + [100 * SECOND + i * 50 * MS for i in range(1202)]
        self.rows = [(stamp, stamp - previous) for previous, stamp in zip([0] + stamps, stamps)]

    def write_ledger(self, *, pid=4, incomplete=0):
        self.ledger.write_bytes(HEADER.pack(MAGIC, pid, len(self.rows), incomplete) +
                                b''.join(FRAME.pack(*row) for row in self.rows))

    def test_selects_retry_and_excludes_frames_at_both_edges(self):
        self.write_ledger()
        result = summarize(self.run_dir, self.measurement)
        self.assertEqual(result['sampled_intervals'], 1199)
        self.assertEqual([result['median_ms'], result['p95_ms'], result['p99_ms']], [50, 50, 50])
        self.assertEqual(result['sampled_frame_time_ms'], 59_950)
        self.assertAlmostEqual(result['sample_window_coverage_percent'], 100 * 1199 / 1200)

    def test_reports_slow_seconds_even_when_mean_exceeds_target(self):
        start = 100 * SECOND
        stamps = [start + i * SECOND // 180 for i in range(30 * 180)]
        stamps += [start + 30 * SECOND + i * SECOND // 90 for i in range(30 * 90 + 2)]
        self.rows = [(stamp, stamp - previous) for previous, stamp in zip([0] + stamps, stamps)]
        self.write_ledger()
        result = summarize(self.run_dir, self.measurement, target_fps=120)
        average = result['sampled_intervals'] * 1000 / result['sampled_frame_time_ms']
        self.assertGreater(average, 120)
        cadence = result['target_cadence']
        self.assertEqual(cadence['full_seconds_meeting_target'], 30)
        self.assertEqual(cadence['frames_per_full_second'][:29], [180] * 29)
        self.assertEqual(cadence['frames_per_full_second'][30:], [90] * 29)
        self.assertEqual(cadence['frames_within_budget'], 30 * 180 - 1)

    def test_rejects_missing_or_inflated_durations(self):
        self.rows[100] = (self.rows[100][0], 10 * SECOND)
        self.write_ledger()
        with self.assertRaisesRegex(ValueError, 'durations do not cover'):
            summarize(self.run_dir, self.measurement)
        self.rows[100] = (self.rows[100][0], 0)
        self.write_ledger()
        with self.assertRaisesRegex(ValueError, 'missing or invalid'):
            summarize(self.run_dir, self.measurement)

    def test_rejects_bad_pid_overflow_and_truncation(self):
        for arguments in ({'pid': 5}, {'incomplete': 1}):
            with self.subTest(**arguments):
                self.write_ledger(**arguments)
                with self.assertRaisesRegex(ValueError, 'Incomplete or unrelated'):
                    summarize(self.run_dir, self.measurement)
        self.write_ledger()
        self.ledger.write_bytes(self.ledger.read_bytes()[:-1])
        with self.assertRaisesRegex(ValueError, 'Incomplete or unrelated'):
            summarize(self.run_dir, self.measurement)

    def test_disqualifies_clock_reads_outside_sample_and_contended_windows(self):
        self.write_ledger()
        self.measurement['frame_time_window']['after']['after_ns'] += MS
        with self.assertRaisesRegex(ValueError, 'inside the Minecraft sample'):
            summarize(self.run_dir, self.measurement)
        self.measurement['eligible'] = False
        with self.assertRaisesRegex(ValueError, 'requires a complete scene sample'):
            summarize(self.run_dir, self.measurement)

    def test_retries_hpet_low_word_rollover(self):
        class Monitor:
            reads = iter((10_000_000, 50, 1, 0xfffffff8, 2, 2, 25, 2))
            commands_seen = []

            def commands(self, commands, *, delay):
                self.commands_seen.extend(commands)
                address = int(commands[0].split()[-1], 16)
                return [f'{address:016x}: 0x{next(self.reads):08x}\r\n(qemu) ']

        trial = Monitor()
        with patch('minecraft_frame_time.time.monotonic_ns', side_effect=range(16)):
            result = guest_clock(trial, 0xffffffff80000000)
        self.assertEqual(result, {'guest_ns': ((2 << 32) + 25) * 10 - 50, 'before_ns': 12, 'after_ns': 13})
        self.assertEqual(trial.commands_seen[:2], ['xp/1wx 0xfed00004', 'x/1gx 0xffffffff80000000'])


if __name__ == '__main__':
    unittest.main()
