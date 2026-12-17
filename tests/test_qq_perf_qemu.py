# SPDX-License-Identifier: Apache-2.0
"""Exercise QQ timing and artifact handling with synthetic frames and a fake clock."""
from contextlib import redirect_stderr
import io
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import Mock, patch

import run_linux_ime_qemu as ime
import run_qq_interaction_qemu as interaction
import run_qq_perf_qemu as perf
from test_qq_qemu import panel


class Clock:
    now = 0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds


def account(letters, caret=False):
    rgb = bytearray(panel("account"))
    header = len(rgb) - 1280 * 768 * 3
    for y in range(197, 213):
        offset = header + (y * 1280 + 192 - letters * 6) * 3
        length = (letters * 11 + 2 * caret) * 3
        rgb[offset:offset + length] = bytes(length)
    return rgb


class QQPerformanceTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name)
        self.clock = Clock()
        self.vm = Mock(runtime=self.path, timeline=[])
        self.vm.healthy.return_value = "execve process name :qq \nWAYLAND_NATIVE_WINDOW"
        self.clock_patch = patch.object(perf, "time", self.clock)
        self.clock_patch.start()
        self.addCleanup(self.clock_patch.stop)

    def send(self, command):
        self.vm.timeline.append({"command": command, "sent_ns": round(self.clock.now * 1e9)})

    def test_actual_click_times_disk_deltas_and_only_synthetic_keys(self):
        self.send("mouse_button 1")
        self.clock.sleep(.18)
        self.vm.healthy.side_effect = ["", self.vm.healthy.return_value, self.vm.healthy.return_value, ""]
        self.vm.approve_permission.side_effect = lambda: click(400, 646)
        state = {"panel": "scan", "letters": 0, "reads": 0}

        def click(x, y):
            self.clock.sleep(1)
            self.send("mouse_button 1")
            self.clock.sleep(.18)
            if (x, y) == (150, 455):
                state["panel"] = "account"
            return True

        def monitor(command):
            self.send(command)
            if command == "info blockstats":
                state["reads"] += 1
                return (f"cdrom: rd_bytes=1000\nsystem: rd_bytes={state['reads']} wr_bytes=1 "
                        "rd_operations=1 wr_operations=2 flush_operations=3")
            if command.startswith("screendump "):
                self.clock.sleep(.02)
                frame = panel("scan") if state["panel"] == "scan" else account(state["letters"])
                (self.path / "panel.tmp").write_bytes(frame)
                return
            self.assertIn(command, ("sendkey w 35", "sendkey backspace 35"))
            state["letters"] += 1 if command == "sendkey w 35" else -1
            self.clock.sleep(.03 if command == "sendkey w 35" else .05)

        self.vm.click.side_effect = click
        self.vm.monitor.side_effect = monitor
        result = {}
        perf.measure(self.vm, None, True, 20, result=result)
        self.assertEqual(result["permission_clicks_seconds"], [1.18])
        self.assertEqual((result["scan_seconds"], result["account_seconds"]), (1.58, 2.78))
        self.assertEqual(result["exec_to_scan_seconds"], .02)
        self.assertAlmostEqual(result["switch_to_account_seconds"], .2)
        for key, milliseconds in (("w", 50), ("backspace", 70)):
            self.assertEqual([round(value) for value in result["samples_ms"][key]], [milliseconds] * 6)
            self.assertAlmostEqual(result[key + "_ms"], milliseconds)
        self.assertAlmostEqual(result["input_ms"], 60)
        self.assertAlmostEqual(result["worst_interaction_ms"], 200)
        self.assertTrue(all(delta["rd_bytes"] == 1 for delta in result["blockstats"].values()))
        self.assertEqual([c.args for c in self.vm.click.call_args_list], [(150, 455), (110, 205)])
        self.vm.key.assert_not_called()
        self.vm.text.assert_not_called()
        self.assertFalse(list(self.path.iterdir()))

    def test_one_late_frame_fails_even_if_the_median_is_fast(self):
        result = {"switch_to_account_seconds": 2.999, "samples_ms": {"w": [14, 35, 23], "backspace": [16]}}
        perf.check_interactions(result)
        self.assertEqual(result["worst_interaction_ms"], 2999)
        result["switch_to_account_seconds"] = 3.0
        with self.assertRaisesRegex(AssertionError, "3000 ms"):
            perf.check_interactions(result)
        result["switch_to_account_seconds"] = .2
        result["samples_ms"]["backspace"].append(3601)
        with self.assertRaisesRegex(AssertionError, "3601 ms"):
            perf.check_interactions(result)

    def test_disk_delta_rejects_disappearing_or_reset_counters(self):
        before = {"wr_bytes": 256, "flush_operations": 3}
        self.assertEqual(perf.counter_delta(before, {"wr_bytes": 393, "flush_operations": 3}),
                         {"wr_bytes": 137, "flush_operations": 0})
        for after in ({"wr_bytes": 512}, {"wr_bytes": 0, "flush_operations": 6}):
            with self.assertRaisesRegex(AssertionError, "changed or reset"):
                perf.counter_delta(before, after)

    def test_each_interaction_has_separate_disk_counters(self):
        result = {"rounds": 1, "samples_seconds": {"click": [], "key": [], "wheel": []}, "worst_seconds": {}}
        events = []

        def snapshot(vm):
            events.append("snapshot")
            return {"wr_bytes": 256 * len(events)}

        def sample(vm, command, expected):
            events.append(expected)
            return .125

        with patch.object(interaction, "wait_ready"), patch.object(interaction, "move"), \
                patch.object(interaction, "counters", snapshot), patch.object(interaction, "latency", sample), \
                patch.object(interaction, "time", self.clock):
            interaction.exercise(self.vm, None, None, 10, result=result)
        self.assertEqual(events, [e for action in ("first", "key", "wheel")
                                  for e in ("snapshot", action, "snapshot")])
        self.assertEqual(result["blockstats"], {k: [{"wr_bytes": 512}] for k in ("click", "key", "wheel")})

    def test_each_writer_must_advance_and_partial_records_do_not_count(self):
        def record(number):
            return struct.pack("<I248xI", number, number ^ 0xffffffff)

        result = {"writers": 2}
        disk = Mock()
        disk.read_file.side_effect = [b"", bytes(256), record(10), record(12), record(18), record(12)]
        perf.record_progress(disk, result, "scan")
        self.assertEqual(result["writer_counts"], {"scan": [10, 12]})
        with self.assertRaisesRegex(AssertionError, "did not advance"):
            perf.record_progress(disk, result, "focus")
        self.assertEqual(result["writer_counts"]["focus"], [18, 12])

    def test_invalid_guest_cpu_advertisement_is_reported_with_its_source(self):
        disk = Mock()
        for bit, message in ((1, "CPUID"), (2, "/proc/cpuinfo"), (4, "missing SSE2")):
            with self.subTest(bit=bit), self.assertRaisesRegex(AssertionError, message):
                disk.read_file.return_value = struct.pack("<II244xI", 1, bit, 0xfffffffe)
                perf.writer_counts(disk, 1)

    def test_rejects_prefilled_text_and_extra_letters_before_typing(self):
        double = 1280, 768, account(2).split(b"\n", 3)[3]
        single = 1280, 768, account(1, True).split(b"\n", 3)[3]
        with patch.object(perf, "capture", return_value=double):
            with self.assertRaisesRegex(AssertionError, "unexpected QQ account text"):
                perf.key_latency(self.vm, "w", 1)
        self.vm.monitor.assert_not_called()
        self.assertFalse(perf.matches_count(double, 1))
        self.assertTrue(perf.matches_count(single, 1))

    def test_load_probe_needs_a_complete_frame_and_actual_writes(self):
        pixels = bytearray(bytes.fromhex(interaction.COLORS["wheel"]) * (1280 * 768))
        frame = (1280, 768, pixels)
        self.assertTrue(interaction.visible(frame, "wheel"))
        self.assertFalse(interaction.visible(frame, "key"))
        pixels[(1280 * 550 + 870) * 3] = 0
        self.assertFalse(interaction.visible(frame, "wheel"))
        self.assertFalse(interaction.visible((1280, 768, b""), "wheel"))
        result = {"writers": 2, "rounds": 5, "burst": 32, "worst_seconds": {"click": 2.999, "key": .1, "wheel": .2}}
        record = [17, 4, 149, 151] + [0] * 59 + [32]
        interaction.verify_progress(result, struct.pack("<64I", *record))
        self.assertEqual(result["worker_writes"], [149, 151])
        for index, value in ((0, 16), (1, 3), (2, 1), (3, 1), (63, 31)):
            incomplete = record.copy()
            incomplete[index] = value
            with self.assertRaisesRegex(AssertionError, "writes did not complete"):
                interaction.verify_progress(result, struct.pack("<64I", *incomplete))
        result.update(lookups=32, reads=1536)
        with self.assertRaisesRegex(AssertionError, "path lookups"):
            interaction.verify_progress(result, struct.pack("<64I", *record))
        record[61] = 32 * result["rounds"]
        with self.assertRaisesRegex(AssertionError, "page reads"):
            interaction.verify_progress(result, struct.pack("<64I", *record))
        record[62] = 1536 * result["rounds"]
        interaction.verify_progress(result, struct.pack("<64I", *record))
        result["worst_seconds"]["key"] = 3.0
        with self.assertRaisesRegex(AssertionError, "strictly less"):
            interaction.verify_progress(result, struct.pack("<64I", *record))

    def test_caret_and_frame_at_deadline_are_not_key_responses(self):
        frames = iter([(account(0), 0), (account(0, True), .25), (account(1), 4.74)])

        def monitor(command):
            self.send(command)
            if command.startswith("screendump "):
                pixels, delay = next(frames)
                self.clock.sleep(delay)
                (self.path / "panel.tmp").write_bytes(pixels)

        self.vm.monitor.side_effect = monitor
        with self.assertRaisesRegex(AssertionError, "timeout.*display w"):
            perf.key_latency(self.vm, "w", 1)
        self.assertFalse(list(self.path.iterdir()))

    def test_chinese_selection_includes_key_delivery_and_checks_the_frame_deadline(self):
        evidence = []
        self.vm.key.side_effect = lambda key: self.clock.sleep(.25)
        self.vm.monitor.side_effect = lambda command: self.clock.sleep(.25 if not evidence else 2.75)
        with patch.object(ime, "time", self.clock), patch.object(ime.qq, "exercise"), \
                patch.object(ime.qq, "read_ppm", return_value=(1, 1, b"abc")), \
                patch.object(ime.qq, "ppm_to_png"), patch.object(ime, "qq_words_visible", return_value=True):
            with self.assertRaisesRegex(AssertionError, "within 3 seconds"):
                ime.exercise_qq(self.vm, None, None, 120, evidence=evidence)
        self.assertEqual(evidence, [{"key": "spc", "words": 1, "selection_ms": 500}])
        self.assertFalse((self.path / "qq-ime-2.ppm").exists())

    def test_late_scan_frame_never_triggers_a_click(self):
        self.send("mouse_button 1")
        self.clock.sleep(.18)

        def monitor(command):
            self.clock.sleep(.82)
            (self.path / "panel.tmp").write_bytes(panel("scan"))

        self.vm.monitor.side_effect = monitor
        with patch.object(perf, "counters", return_value={"rd_bytes": 0}), \
                self.assertRaisesRegex(AssertionError, "timeout.*scan"):
            perf.measure(self.vm, None, True, 1, result={})
        self.vm.click.assert_not_called()
        self.assertFalse(list(self.path.iterdir()))

    def test_reject_missing_system_counters_and_remove_failed_dump(self):
        self.vm.monitor.return_value = "cdrom: rd_bytes=1000"
        with self.assertRaisesRegex(AssertionError, "missing system disk"):
            perf.counters(self.vm)
        self.vm.monitor.side_effect = lambda _: (self.path / "panel.tmp").write_bytes(b"truncated")
        with self.assertRaises(ValueError):
            perf.capture(self.vm)
        self.assertFalse(list(self.path.iterdir()))

    def test_explicit_online_fresh_copies_and_failed_runs_are_reported(self):
        source, output = self.path / "clean.img", self.path / "report"
        source.touch()
        args = ["--image", str(source), "--output", str(output), "--runs", "2"]

        def timeout(image, folder, *args, **kwargs):
            if folder.name == "run-02":
                (folder / "serial.log").write_text("execve process name :qq \n[linux-fault] task=pool sig=4 trap=6\n")
            raise AssertionError("timeout")

        with patch.object(perf, "seed_copy", side_effect=lambda src, work, *_: work / "desktop.img") as seed, \
                patch.object(perf.qq, "boot", side_effect=timeout) as boot, \
                patch.object(perf.qq, "require_unlocked"), patch.dict(os.environ):
            with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                perf.main(args)
            seed.assert_not_called()
            with self.assertRaisesRegex(SystemExit, "0/2"):
                perf.main([*args, "--online"])
        self.assertEqual(boot.call_count, 2)
        self.assertEqual(len({c.args[0] for c in boot.call_args_list}), 2)
        self.assertTrue(all(c.args[0] != source and c.kwargs["keep_screenshots"] == set() for c in boot.call_args_list))
        self.assertTrue(all(c.args[0] == source and c.args[2] == "qq-online" for c in seed.call_args_list))
        report = json.loads((output / "result.json").read_text())
        self.assertEqual(report["status"], "FAIL")
        self.assertEqual([r["error"] for r in report["runs"]],
                         ["timeout", "guest failure: [linux-fault] task=pool sig=4 trap=6"])
        self.assertNotIn("medians", report)


if __name__ == "__main__":
    unittest.main()
