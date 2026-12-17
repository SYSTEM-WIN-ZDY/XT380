# SPDX-License-Identifier: Apache-2.0
"""Check the scheduler-time partition used for render-submit gaps."""

import unittest

from attribute_minecraft_render_gaps import split_scheduler_interval
from attribute_render_schedule import Decision


class RenderGapPartitionTest(unittest.TestCase):
    def setUp(self):
        self.events = [
            Decision(1, 3, 0, 0, 0, 7, 0, 42, 0, 0, 0, 0, 0),
            Decision(20, 25, 0, 0, 0, 42, 0, 42, 0, 0, 0, 0, 0),
            Decision(50, 53, 0, 0, 0, 42, 0, 8, 0, 0, 0, 0, 0),
            Decision(80, 85, 0, 0, 0, 8, 0, 42, 0, 0, 0, 0, 0),
        ]
        self.starts = [event.entered for event in self.events]
        self.exits = [event.exited for event in self.events]

    def test_partitions_task_ownership_and_interrupt_time(self):
        actual = split_scheduler_interval(10, 90, self.events, self.starts, self.exits, 42)
        self.assertEqual(actual, (40, 27, 13))
        self.assertEqual(sum(actual), 80)

    def test_handles_a_gap_that_begins_during_an_interrupt(self):
        actual = split_scheduler_interval(51, 70, self.events, self.starts, self.exits, 42)
        self.assertEqual(actual, (0, 17, 2))
        self.assertEqual(sum(actual), 19)

    def test_rejects_a_gap_without_preceding_scheduler_state(self):
        with self.assertRaisesRegex(ValueError, "does not cover a frame gap"):
            split_scheduler_interval(10, 30, self.events[1:], self.starts[1:], self.exits[1:], 42)


if __name__ == "__main__":
    unittest.main()
