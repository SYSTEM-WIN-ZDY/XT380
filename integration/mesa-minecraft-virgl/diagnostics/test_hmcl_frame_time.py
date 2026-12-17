# SPDX-License-Identifier: Apache-2.0
"""Periodic HMCL frame ledgers and full-second guest time windows."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import zlib

import hmcl_frame_time as trace


SECOND = trace.SECOND
MS = 1_000_000
START = 12 * SECOND


def block(rows, *, first=0, pid=19, flags=0, clock=None):
    now = clock if clock is not None else rows[-1][0] + 1
    data = trace.HEADER.pack(trace.MAGIC, pid, first, len(rows), now, now // MS, now + 1, flags)
    data += b''.join(trace.FRAME.pack(*row) for row in rows)
    return data + trace.CRC.pack(zlib.crc32(data))


def anchors():
    def guest(tick):
        return {'guest_ns': tick, 'before_ns': tick + SECOND, 'after_ns': tick + SECOND + MS}
    return {'before': guest(START - SECOND // 2), 'after': guest(START + 60 * SECOND + SECOND // 2)}


class PeriodicFramesTest(unittest.TestCase):
    def setUp(self):
        # Extra frames on both sides and one completion exactly on each boundary.
        self.rows = [(START + i * 10 * MS, 10 * MS) for i in range(-1, 6002)]
        self.data = b''.join(block(self.rows[i:i + 1000], first=i) for i in range(0, len(self.rows), 1000))

    def test_exact_window_and_cli(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'frames.bin').write_bytes(self.data)
            (path / 'clock.json').write_text(json.dumps(anchors()))
            output = subprocess.check_output([sys.executable, '-B', trace.__file__, path / 'frames.bin',
                                              '--clock', path / 'clock.json'])
        result = json.loads(output)
        self.assertEqual((result['client_pid'], result['total_frames'], result['blocks']), (19, 6003, 7))
        sample = result['sample']
        self.assertEqual(sample['guest_sample_bounds_ns'], [START, START + 60 * SECOND])
        self.assertEqual((sample['completed'], sample['fps'], sample['seconds_at_least_60']), (6000, 100, 60))
        self.assertEqual(sample['fps_by_second'], [100] * 60)
        self.assertEqual(sample['rolling_min_fps'], 100)
        self.assertEqual((sample['sampled_intervals'], sample['p95_ms']), (5999, 10))

    def test_rolling_minimum_includes_stalls_across_second_boundaries(self):
        # The two aligned seconds have 75 frames each. A stall around
        # their boundary leaves just 50 in the worst sliding second.
        stamps = [START + i * 10 * MS for i in range(-1, 202) if not 76 <= i <= 125]
        rows = [(stamps[0], 10 * MS)] + [(t, t - prev) for prev, t in zip(stamps, stamps[1:])]
        sample = trace.measure(rows, START, 2)
        self.assertEqual(sample['fps_by_second'], [75, 75])
        self.assertEqual(sample['rolling_min_fps'], 50)
        self.assertEqual(trace.minimum_window_fps(stamps, START, START + SECOND), 75)
        self.assertEqual(trace.minimum_window_fps([START, START + 2 * SECOND], START, START + 2 * SECOND), 0)

    def test_minimum_at_end_and_incomplete_second(self):
        stamps = [START + i * 10 * MS for i in range(176)]
        self.assertEqual(trace.minimum_window_fps(stamps, START, START + 2 * SECOND), 75)
        with self.assertRaisesRegex(ValueError, 'at least one second'):
            trace.minimum_window_fps(stamps, START, START + SECOND - 1)

    def test_slow_seconds_and_boundary_completion(self):
        # At the first-second boundary the exact completion belongs to the first second.
        rows = [(START, 1)]
        for i, rate in enumerate([60, 40, 110]):
            for frame in range(1, rate + 1):
                stamp = START + i * SECOND + frame * SECOND // rate
                rows.append((stamp, stamp - rows[-1][0]))
        sample = trace.measure(rows, START, 3)
        self.assertEqual(sample['fps_by_second'], [60, 40, 110])
        self.assertEqual((sample['fps'], sample['seconds_at_least_60']), (70, 2))

    def test_partial_final_block_requires_opt_in_and_full_scene(self):
        for partial in (self.data[:-1], self.data[:-trace.HEADER.size - 4]):
            with self.assertRaisesRegex(ValueError, 'partial final block'):
                trace.parse(partial)
            _, rows, _, tail = trace.parse(partial, True)
            self.assertGreater(tail, 0)
            self.assertEqual(trace.measure(rows, START, 59)['completed'], 5900)
            with self.assertRaisesRegex(ValueError, 'does not span'):
                trace.measure(rows, START, 60)

    def test_crc_and_unrelated_data_never_salvaged(self):
        corrupt = bytearray(self.data)
        corrupt[trace.HEADER.size + 12] ^= 1
        with self.assertRaisesRegex(ValueError, 'CRC'):
            trace.parse(corrupt, True)
        first = block(self.rows[:5])
        for suffix in (b'bad', block(self.rows[5:10], first=5, pid=20), block(self.rows[5:10], first=6),
                       block(self.rows[5:10], first=5, flags=1), block(self.rows[4:10], first=5),
                       block(self.rows[5:10], first=5, clock=START)):
            with self.subTest(size=len(suffix)), self.assertRaises(ValueError):
                trace.parse(first + suffix, True)

    def test_empty_blocks_and_no_chart(self):
        empty = block([], clock=MS)
        self.assertEqual(trace.parse(empty + self.data)[1], self.rows)
        with self.assertRaisesRegex(ValueError, 'missing chart'):
            trace.parse(empty)

    def test_clock_step_delayed_read_and_short_coverage(self):
        for key, delta in [('guest_ns', -2 * SECOND), ('before_ns', -200 * MS), ('after_ns', 200 * MS)]:
            clock = anchors()
            clock['after'][key] += delta
            with self.subTest(key=key), self.assertRaises(ValueError):
                trace.centered_start(clock, 60)
        with self.assertRaisesRegex(ValueError, 'shorter'):
            trace.centered_start(anchors(), 62)

    def test_rejects_zero_and_inflated_durations(self):
        for duration in (0, 2 * SECOND):
            rows = self.rows.copy()
            rows[12] = (rows[12][0], duration)
            with self.subTest(duration=duration), self.assertRaises(ValueError):
                trace.measure(rows, START, 60)


if __name__ == '__main__':
    unittest.main()
