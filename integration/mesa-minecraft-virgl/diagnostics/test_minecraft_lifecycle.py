# SPDX-License-Identifier: Apache-2.0
"""Tests for Java process-exit records in the serial log."""

import unittest

from minecraft_lifecycle import java_exit_observed, java_group_exit


FRAME_OUTPUT = (
    '[xapi-serial task=wayland ptr=0x400000ffd2b0] '
    'WAYLAND_WINDOW_FRAMES surface=17 frames=6578 gpu=6578 cpu=0 capture_reads=0\n'
)


class MinecraftLifecycleTest(unittest.TestCase):
    def test_accepts_exit_group_named_after_a_java_thread(self):
        serial = (
            'execve process name :java\n'
            'sys_exit: Thread StreamCloser exit with code 0.\n'
            'sys_exit: Thread Client Shutdown exit with code 0.\n'
            'sys_exit: Thread Logging-Cleaner exit with code 0.\n'
            'sys_exit: Thread VM Periodic Tas exit with code 0.\n'
            + FRAME_OUTPUT +
            'task: Process StreamCloser exit with code 0.\n'
        )
        self.assertEqual(java_group_exit(serial), ('StreamCloser', 0))
        self.assertTrue(java_exit_observed(serial))

    def test_accepts_exit_group_named_after_the_frame_ledger_writer(self):
        serial = (
            'execve process name :java \n' + FRAME_OUTPUT +
            'sys_exit: Thread Frame time writ exit with code 0.\n'
            'task: Process Frame time writ exit with code 0.\n'
        )
        self.assertEqual(java_group_exit(serial), ('Frame time writ', 0))
        self.assertTrue(java_exit_observed(serial))
        self.assertFalse(java_exit_observed(serial.replace(FRAME_OUTPUT, '')))

    def test_requires_the_matching_java_thread_exit_and_rendered_frames(self):
        missing_thread_exit = (
            'execve process name :java\n' + FRAME_OUTPUT +
            'task: Process StreamCloser exit with code 0.\n'
        )
        missing_frame_output = (
            'execve process name :java\n'
            'sys_exit: Thread StreamCloser exit with code 0.\n'
            'task: Process StreamCloser exit with code 0.\n'
        )
        self.assertFalse(java_exit_observed(missing_thread_exit))
        self.assertFalse(java_exit_observed(missing_frame_output))

    def test_rejects_nonzero_or_ambiguous_java_exits(self):
        nonzero = (
            'execve process name :java\n'
            'sys_exit: Thread StreamCloser exit with code 0.\n'
            + FRAME_OUTPUT +
            'task: Process StreamCloser exit with code -1.\n'
        )
        multiple_launches = (
            'execve process name :java\nexecve process name :java\n'
            'sys_exit: Thread StreamCloser exit with code 0.\n'
            + FRAME_OUTPUT +
            'task: Process StreamCloser exit with code 0.\n'
        )
        self.assertFalse(java_exit_observed(nonzero))
        self.assertIsNone(java_group_exit(multiple_launches))


if __name__ == '__main__':
    unittest.main()
