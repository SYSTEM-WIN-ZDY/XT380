# SPDX-License-Identifier: Apache-2.0
"""Check offline sheet latency and conservative matching to VirGL output."""

import unittest

from hmcl_frame_delays import DIRECT, PIXELS, SHEET, summarize


def frame(seq, **changes):
    fields = dict(DIRECT, seq=seq, requests=3, request_span_us=13000, queue_us=20000, wall_us=50000,
                  request_to_frame_done_us=70000, compose_us=26000, direct_api_us=14000,
                  resume=4, yield_non_cpu=4, compose_batches=1)
    fields.update(changes)
    return SHEET + ' ' + ' '.join(f'{k}={v}' for k, v in fields.items())


def output(draw=10000, pixels=PIXELS, fence=1):
    return (f'VIRGL_OUTPUT pixels={pixels} regions=1 draw_us={draw} set_us=100 flush_us=250 '
            f'fence={fence} sleeps=3 sleep_us=600')


class FrameDelayTest(unittest.TestCase):
    def test_first_latest_and_unaccounted_time_use_per_frame_differences(self):
        result = summarize('\n'.join([frame(3), frame(4, requests=1, request_span_us=0, queue_us=10000,
                                                    request_to_frame_done_us=60001, compose_us=18000, resume=6)]))
        self.assertEqual(result['merged_frames'], 1)
        self.assertEqual(result['first_request_to_done_us'], {'count': 2, 'p50': 65000.5, 'p95': 70000})
        self.assertEqual(result['latest_request_to_done_us'], {'count': 2, 'p50': 58500.5, 'p95': 60001})
        self.assertEqual(result['wall_minus_compose_us']['p50'], 28000)
        self.assertEqual(result['direct_api_us']['p95'], 14000)
        self.assertEqual(result['resume']['p50'], 5)
        self.assertIn('64th', result['scope'])
        self.assertNotIn('fps', result)

    def test_periodic_samples_include_fast_and_slow_completions(self):
        fast = frame(64, request_span_us=10, queue_us=20, wall_us=6000, request_to_frame_done_us=6020,
                     compose_us=5000, direct_api_us=2000)
        report = summarize('\n'.join((fast, frame(65), frame(128))))
        self.assertEqual(report['periodic_samples'], 2)
        self.assertEqual(report['below_8ms_samples'], 1)

    def test_filters_wrong_path_invalid_timings_and_malformed_fields(self):
        for changes in ({'rects': 2}, {'damage_px_sum': 1280 * 768}, {'selected_direct_gpu': 0},
                        {'all_output_steps_ok': 0}, {'direct_presents': 0}, {'fallback': 1},
                        {'requests': 0}, {'requests': 1}, {'request_span_us': 20001},
                        {'request_to_frame_done_us': 70002}, {'request_to_frame_done_us': 69999},
                        {'compose_us': 50001}, {'direct_api_us': 26001}, {'resume': '-2'}):
            with self.subTest(changes=changes):
                self.assertEqual(summarize(frame(1, **changes))['direct_frames'], 0)
        self.assertEqual(summarize(frame(1) + ' resume=1')['excluded'], {'malformed': 1})
        self.assertEqual(summarize('')['resume'], {'count': 0, 'p50': None, 'p95': None})

    def test_only_one_matching_output_between_consecutive_boundaries(self):
        for gap in ('', 'VIRGL_OUTPUT invalid', output(pixels=123), output(14001),
                    output() + '\n' + output(fence=2), output() + '\nVIRGL_OUTPUT bad',
                    output() + '\nGRAPHICS_LOG_DROPPED 1', 'GRAPHICS_LOG_LIMIT 1\n' + output(),
                    'sheet frame: truncated\n' + output()):
            with self.subTest(gap=gap):
                report = summarize('\n'.join([frame(8), gap, frame(9)]))
                self.assertEqual(report['direct_frames'], 2)
                self.assertEqual(report['draw_us']['count'], 0)

    def test_invalid_sequence_and_gaps_do_not_supply_matching_boundaries(self):
        lines = [frame(0), frame(2), frame(2), output(), frame(3), output(), frame(5), frame(4)]
        report = summarize('\n'.join(lines))
        self.assertEqual(report['excluded']['invalid_sequence'], 4)
        self.assertEqual(report['direct_frames'], 2)
        self.assertEqual(report['draw_us']['count'], 0)

    def test_draw_band_is_half_open_and_other_paths_can_delimit_the_interval(self):
        lines = [frame(20, selected_cpu=1, selected_direct_gpu=0)]
        for index, duration in enumerate((8999, 9000, 11999, 12000), 21):
            lines.extend((output(duration, fence=index), 'INPUT_TIME ignored', frame(index)))
        report = summarize('\n'.join(lines))
        self.assertEqual(report['draw_us'], {'count': 4, 'p50': 10499.5, 'p95': 12000})
        self.assertEqual(report['draw_9_to_12_ms'], 2)


if __name__ == '__main__':
    unittest.main()
