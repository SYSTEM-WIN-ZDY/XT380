# SPDX-License-Identifier: Apache-2.0
"""Exercise the retained guest log join without QEMU or a disk image."""

from pathlib import Path
import sys
import unittest

DIAGNOSTICS = Path(__file__).resolve().parents[1] / 'integration/mesa-minecraft-virgl/diagnostics'
sys.path.insert(0, str(DIAGNOSTICS))
from attribute_sheet_scanout import summarize_sheet_scanouts


FRAME = (
    'sheet frame: seq={seq} requests=2 request_span_us=18000 queue_us=41000 request_to_frame_done_us=112001 '
    'wall_us=71000 compose_us=24000 publish_us=0 present_call_us=0 direct_api_us=9000 '
    'rects=1 damage_px_sum=983040 selected_cpu=0 selected_managed_sync=0 selected_managed_async=0 '
    'selected_direct_gpu=1 ready=1 published=0 present_calls=0 direct_api_ok=1 direct_presents=1 '
    'compose_batches=1 resume=12 yield_frame_cpu=0 yield_compose_cpu=1 yield_non_cpu=11 '
    'fallback=0 fallback_status=0:0 compose_fail=0 compose_status=0 publish_fail=0 '
    'publish_status=0 all_output_steps_ok=1'
)
PRIOR = FRAME.format(seq=88)
CURRENT = FRAME.format(seq=89)
OUTPUT = 'VIRGL_OUTPUT pixels=983040 regions=1 draw_us=1520 set_us=475 flush_us=5250 fence=173 sleeps=1 sleep_us=610'
DEVICE_FRAME = (
    'SHEET_DEVICE_FRAME seq=89 accepted=1 sampled=1 queue_ns=3500000 prepare_ns=725000 '
    'device_observed_ns=8500000 publish_ns=350000 consumer_ns=3000000 worker_sleeps=4 worker_sleep_ns=29000000'
)


class MinecraftScanoutAttributionTests(unittest.TestCase):
    def summarize(self, *lines, fences=(173,)):
        return summarize_sheet_scanouts('\n'.join(lines), set(fences))

    def check_excluded(self, expected, *lines):
        report = self.summarize(*lines)
        self.assertEqual(report['matched'], 0)
        self.assertEqual(report['timings'], {})
        self.assertEqual(report['excluded'], {expected: 1})

    def test_match_fence_and_do_not_subtract_nested_direct_present_twice(self):
        report = self.summarize(PRIOR, 'unrelated guest line', OUTPUT, CURRENT, fences=(172, 173))
        self.assertEqual(report['matched'], 1)
        self.assertEqual(report['scanouts_in_sample'], 2)
        self.assertEqual(report['excluded'], {'missing_guest_output': 1})
        self.assertEqual(report['timings']['latest_request_to_start_us'], {'median': 23000, 'p95': 23000})
        self.assertEqual(report['timings']['frame_wall_outside_timed_calls_us'], {'median': 47000, 'p95': 47000})
        self.assertEqual(report['timings']['non_cpu_yields']['median'], 11)

    def test_require_two_consecutive_complete_sheet_records(self):
        self.check_excluded('missing_sheet_boundary', OUTPUT, CURRENT)
        self.check_excluded('missing_sheet_boundary', PRIOR, OUTPUT)
        self.check_excluded('missing_sheet_boundary', PRIOR, OUTPUT, CURRENT.split(' direct_api_us=')[0])
        self.check_excluded('nonconsecutive_sheet_frames', PRIOR, OUTPUT, FRAME.format(seq=90))
        self.check_excluded('missing_sheet_boundary', PRIOR, OUTPUT, CURRENT + ' rects=1')

    def test_drop_and_limit_markers_break_the_pair(self):
        for marker in ('GRAPHICS_LOG_DROPPED records=1 total=1', 'GRAPHICS_LOG_LIMIT bytes=4193079'):
            with self.subTest(marker=marker):
                self.check_excluded('missing_sheet_boundary', PRIOR, marker, OUTPUT, CURRENT)
                self.check_excluded('missing_sheet_boundary', PRIOR, OUTPUT, marker, CURRENT)

    def test_untracked_or_truncated_output_makes_interval_ambiguous(self):
        self.check_excluded('ambiguous_guest_output', PRIOR, OUTPUT, OUTPUT.replace('fence=173', 'fence=174'), CURRENT)
        self.check_excluded('ambiguous_guest_output', PRIOR, OUTPUT, 'VIRGL_OUTPUT pixels=983040', CURRENT)

    def test_duplicate_guest_fence_is_not_reused_in_another_interval(self):
        self.check_excluded('duplicate_guest_output', PRIOR, OUTPUT, CURRENT, OUTPUT, FRAME.format(seq=90))

    def test_only_use_successful_full_scene_gpu_path(self):
        self.check_excluded('other_sheet_path', PRIOR, OUTPUT, CURRENT.replace('fallback=0', 'fallback=1'))
        self.check_excluded('other_sheet_path', PRIOR, OUTPUT.replace('pixels=983040', 'pixels=409920'), CURRENT)

    def test_queued_backend_draw_can_outlast_guest_present_api_calls(self):
        report = self.summarize(PRIOR, OUTPUT.replace('draw_us=1520', 'draw_us=15000'), CURRENT)
        self.assertEqual(report['matched'], 1)
        self.assertEqual(report['timings']['direct_present_inside_compose_us']['median'], 9000)

    def test_reject_inconsistent_elapsed_times(self):
        self.check_excluded('inconsistent_sheet_timings', PRIOR, OUTPUT,
                            CURRENT.replace('request_span_us=18000', 'request_span_us=42000'))
        self.check_excluded('inconsistent_sheet_timings', PRIOR, OUTPUT,
                            CURRENT.replace('direct_api_us=9000', 'direct_api_us=25000'))

    def test_join_device_phases_by_sheet_sequence_and_report_sleep_separately(self):
        report = self.summarize(PRIOR, OUTPUT, CURRENT, DEVICE_FRAME)['device_fence_observation']
        self.assertEqual(report['complete_frames'], 1)
        self.assertEqual(report['frame_totals_ns']['consumer_ns']['median'], 3000000)
        self.assertEqual(report['frame_totals_ns']['device_observed_ns']['median'], 8500000)
        self.assertEqual(report['frame_totals_ns']['worker_sleep_ns']['median'], 29000000)
        self.assertEqual(report['worker_sleeps_per_frame']['median'], 4)

    def test_incomplete_or_ambiguous_device_record_does_not_produce_percentiles(self):
        for lines, reason in (
            ((DEVICE_FRAME.replace('seq=89', 'seq=88'),), 'missing_or_incomplete_record'),
            (('SHEET_DEVICE_FRAME seq=89 accepted=1',), 'missing_or_incomplete_record'),
            ((DEVICE_FRAME, 'SHEET_DEVICE_FRAME seq=89 accepted=1'), 'ambiguous_sequence'),
            ((DEVICE_FRAME.replace('sampled=1', 'sampled=0'),), 'incomplete_batch_coverage'),
            ((DEVICE_FRAME.replace('consumer_ns=3000000', 'consumer_ns=72000000'),), 'inconsistent_elapsed_time'),
        ):
            with self.subTest(reason=reason):
                report = self.summarize(PRIOR, OUTPUT, CURRENT, *lines)['device_fence_observation']
                self.assertEqual(report['complete_frames'], 0)
                self.assertEqual(report['frame_totals_ns'], {})
                self.assertEqual(report['excluded'], {reason: 1})


if __name__ == '__main__':
    unittest.main()
