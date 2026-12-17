"""Offline fixtures for the real Ninja runner's observed native mouse input."""
import unittest
from unittest.mock import patch

import run_audio_multitask_qemu as runner


class Clock:
    def __init__(self):
        self.now = 0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds


class PointerGuest(runner.NinjaVM):
    def __init__(self, clock, *, window=False, drop_all=False):
        # No processes, files, monitors or guest are opened by these fixtures.
        self.clock = clock
        self.screen_size = (1280, 768)
        self.x, self.y = 128, 557
        self.btn = self.last_btn = 0
        self.timeline, self.commands, self.pending = [], [], []
        self.motion_count = 0
        self.drop_all = drop_all
        self.gui_probe = self
        self.quiet = True
        self.window = {"window": 0x1000, "sheet": 0x2000, "app": "xphoton", "content_width": 1024,
                       "geometry": {"bx": 500, "by": 300, "width": 1048, "height": 645}} if window else None
        self.gui_windows = []
        self.grab = None
        self.late_grab = window
        self.pressed_close = False

    def healthy(self):
        return ""

    def serial(self):
        return ""

    def require_playing(self):
        pass

    def select_window(self, app, label):
        return self.window

    def monitor(self, command):
        self.commands.append((self.clock.now, command, self.x, self.y, self.btn, self.last_btn))
        fields = command.split()
        if fields[0] == "mouse_button":
            buttons = int(fields[1])
            if buttons != self.btn:
                if buttons == 0:
                    assert self.last_btn == 1, "Release sent before the guest processed the press"
                self.pending.append((self.clock.now + .06, "button", buttons))
        elif fields[0] == "mouse_move":
            self.motion_count += 1
            if self.drop_all or self.motion_count == 1:
                return ""  # Injection acknowledgment without guest consumption.
            # Two delayed reports land together after the runner retries. This
            # changes actual motion beyond its most recent requested delta.
            delay = .8 if self.motion_count == 2 else .25 if self.motion_count == 3 else .03
            self.pending.append((self.clock.now + delay, "motion", (int(fields[1]), int(fields[2]))))
        else:
            raise AssertionError("Unexpected host operation: " + command)
        return ""

    def consume(self):
        while True:
            ready = sorted((event for event in self.pending if event[0] <= self.clock.now), key=lambda event: event[0])
            if not ready:
                return
            event = ready[0]
            self.pending.remove(event)
            _, kind, value = event
            if kind == "button":
                self.btn = value
                self.pending.append((self.clock.now + .09, "last_button", value))
                if self.window and value == 1:
                    geometry = self.window["geometry"]
                    self.pressed_close = (self.x, self.y) == (geometry["bx"] + 1023, geometry["by"] + 14)
                    self.grab = (self.x - geometry["bx"], self.y - geometry["by"])
                elif self.window and self.pressed_close and value == 0:
                    self.window = None
            elif kind == "last_button":
                self.last_btn = value
            elif kind == "geometry":
                self.window["geometry"].update(bx=value[0], by=value[1])
            else:
                self.x = max(0, min(1279, self.x + value[0]))
                self.y = max(0, min(767, self.y + value[1]))
                if self.window and self.btn == self.last_btn == 1 and not self.pressed_close:
                    if self.late_grab:
                        # A late title press establishes its offset one motion
                        # later; successful pointer motion alone is not proof
                        # that the window reached a predicted position.
                        self.grab = (self.x - self.window["geometry"]["bx"],
                                     self.y - self.window["geometry"]["by"])
                        self.late_grab = False
                    else:
                        self.pending.append((self.clock.now + .08, "geometry",
                                             (self.x - self.grab[0], self.y - self.grab[1])))

    def read_pointer(self, vm):
        self.consume()
        return {"available": True, "x": self.x, "y": self.y, "btn": self.btn, "last_btn": self.last_btn}

    def snapshot(self, vm):
        self.consume()
        return {"available": True, "windows": [self.window] if self.window else [],
                "focus_sheet": 0x2000 if self.window else 0, "diagnostics": []}

    def read_focus(self, vm):
        return {"available": True, "sheet": 0x2000 if self.window else 0}


class InputFixtures(unittest.TestCase):
    def setUp(self):
        self.clock = Clock()
        self.monotonic = patch.object(runner.time, "monotonic", self.clock.monotonic)
        self.sleep = patch.object(runner.time, "sleep", self.clock.sleep)
        self.monotonic.start()
        self.sleep.start()
        self.addCleanup(self.monotonic.stop)
        self.addCleanup(self.sleep.stop)

    def test_lost_and_coalesced_motion_reaches_actual_permission_button(self):
        vm = PointerGuest(self.clock)
        vm.move(220, 646)
        self.assertEqual((vm.x, vm.y), (220, 646))
        self.assertGreater(vm.motion_count, 4)
        self.assertFalse(any(command == "mouse_move -100 -100" for _, command, *_ in vm.commands))
        for _, command, *_ in vm.commands:
            if command.startswith("mouse_move "):
                self.assertLessEqual(max(abs(int(part)) for part in command.split()[1:]), 32)

    def test_click_waits_for_both_button_states(self):
        vm = PointerGuest(self.clock)
        vm.click(220, 646)
        press = next(event for event in vm.commands if event[1] == "mouse_button 1")
        release = next(event for event in vm.commands if event[1] == "mouse_button 0" and event[0] > press[0])
        self.assertEqual(press[2:4], (220, 646))
        self.assertEqual(release[4:], (1, 1))
        self.assertEqual((vm.btn, vm.last_btn), (0, 0))

    def test_native_close_uses_observed_geometry_after_late_drag(self):
        vm = PointerGuest(self.clock, window=True)
        app = {"name": "xphoton", "window": 0x1000, "sheet": 0x2000, "pid": 42}
        vm.gui_windows.append(app)
        vm.close_quiet(app, "fixture-close")
        self.assertIsNone(vm.window)
        self.assertEqual(app["origin"], [32, 64])
        self.assertTrue(app["window_closed_observed"])
        self.assertEqual((vm.btn, vm.last_btn), (0, 0))
        self.assertFalse(vm.gui_windows)

    def test_permanently_missing_motion_fails_with_a_bound(self):
        vm = PointerGuest(self.clock, drop_all=True)
        with self.assertRaisesRegex(AssertionError, "Actual pointer did not reach"):
            vm.move(220, 646)
        self.assertLess(self.clock.now, 21)
        self.assertEqual((vm.btn, vm.last_btn), (0, 0))


if __name__ == "__main__":
    unittest.main()
