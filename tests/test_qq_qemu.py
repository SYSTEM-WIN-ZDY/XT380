# SPDX-License-Identifier: Apache-2.0
"""Check QQ cold-start measurement and artifact handling without a VM or credentials."""
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, call, patch

import run_qq_qemu as qq
import run_wine_qemu as wine


def panel(name):
    """Synthetic color blocks matching the pinned UI regions, with no actual QR data."""
    width, height = 1280, 768
    pixels = bytearray(b"\xff" * (width * height * 3))

    def fill(x, y, w, h, rgb):
        for row in range(y, y + h):
            start = (row * width + x) * 3
            pixels[start:start + 3 * w] = bytes(rgb) * w

    if name in ("logo", "scan", "offline"):
        fill(165, 79, 55, 28, (20, 150, 255))
    if name == "scan":
        fill(102, 186, 180, 183, (0, 0, 0))
    elif name == "offline":
        fill(154, 156, 78, 90, (204, 204, 204))
        fill(130, 270, 125, 40, (0, 0, 0))
    elif name == "account":
        fill(170, 112, 45, 20, (250, 0, 0))
        fill(85, 345, 70, 20, (0, 120, 255))
    return b"P6\n1280 768\n255\n" + pixels


class QQColdStartTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="qq-evidence-test-")
        self.addCleanup(temporary.cleanup)
        self.output = Path(temporary.name)

    def exercise(self, online, frames):
        vm = Mock(runtime=self.output)
        vm.healthy.return_value = "execve process name :qq \nWAYLAND_NATIVE_WINDOW\nWAYLAND_FRAME size=320x460 "
        clock = Mock()
        clock.monotonic.return_value = 0

        def advance(seconds):
            clock.monotonic.return_value += seconds

        clock.sleep.side_effect = advance

        def dump(command):
            self.assertEqual(command, "screendump " + str(self.output / "panel.tmp"))
            (self.output / "panel.tmp").write_bytes(panel(frames[clock.monotonic()]))

        vm.monitor.side_effect = dump
        metrics = {"first_panel_seconds": None, "scan_seconds": None, "completion_seconds": None}
        with patch.object(qq, "time", clock):
            qq.exercise(vm, None, online, len(frames), metrics=metrics)
        vm.text.assert_not_called()
        vm.key.assert_not_called()
        return vm, metrics

    def test_online_requires_scan_and_stable_account_without_recording_scan(self):
        vm, metrics = self.exercise(True, ["blank", "logo", "scan", "account", "account", "account"])
        self.assertEqual(metrics, {"first_panel_seconds": 1, "scan_seconds": 2, "completion_seconds": 3})
        vm.click.assert_called_once_with(150, 455)
        self.assertEqual(sorted(f.name for f in self.output.iterdir()), ["qq-account.png", "qq-account.ppm"])
        self.assertEqual((self.output / "qq-account.ppm").read_bytes(), panel("account"))

    def test_existing_account_or_stale_profile_is_rejected_before_seeding(self):
        for marker in (wine.HOME, "/system/config/usereg.dat", "/system/config/usereg.dat.pending",
                       "/system/config/usereg.dat.commit"):
            for present_on_source in (True, False):
                with self.subTest(marker=marker, source=present_on_source), \
                        patch.object(qq, "GuestExt4") as guest, patch.object(qq.shutil, "copyfile") as copy, \
                        patch.object(qq, "seed_existing_image") as seed:
                    disk = guest.return_value.__enter__.return_value
                    disk.exists.side_effect = lambda name: name == marker and (present_on_source or copy.called)
                    with self.assertRaisesRegex(ValueError, "fresh base image"):
                        qq.seed_copy("source.img", self.output)
                    self.assertEqual(copy.call_count, int(not present_on_source))
                    seed.assert_not_called()
                    disk.read_file.assert_not_called()

    def test_offline_resets_stability_timer_and_never_clicks_the_icon_again(self):
        vm, metrics = self.exercise(False, ["logo", "offline", "logo", "offline", "offline", "offline"])
        self.assertEqual(metrics, {"first_panel_seconds": 0, "scan_seconds": None, "completion_seconds": 3})
        vm.click.assert_not_called()
        self.assertTrue((self.output / "qq-offline.png").is_file())

    def test_timeout_does_not_accept_a_logo_or_repeat_a_scan_click(self):
        with self.assertRaisesRegex(AssertionError, "timeout waiting for QQ account"):
            self.exercise(True, ["logo", "scan", "scan", "scan"])
        self.assertFalse(list(self.output.iterdir()))

    def test_serial_failure_markers(self):
        for marker in ("[frame-failure] count=128", "[linux-fault] task=qq sig=11", "WSOD HALTED",
                       "Cannot map ELF /opt/QQ/qq"):
            with self.subTest(marker=marker), self.assertRaisesRegex(AssertionError, "guest failure"):
                qq.check_serial("normal\n" + marker + "\n")
        qq.check_serial("[linux-fault] task=qqtest sig=11\n[linux-fault] pid=123\nexec task=qq ")

    def test_worker_and_page_faults_only_count_after_qq_exec(self):
        launch = "execve process name :qq \r\n"
        for detail in ("task=pool sig=4 trap=6", "task=ThreadPoolForeg sig=11 trap=13", "pid=123 tid=456"):
            fault = f"[linux-fault] {detail} rip=abcd addr=0 map=0 offset=0\r\n"
            with self.subTest(detail=detail):
                # An unrelated process can fault during desktop startup. A
                # handled trap also differs from an unhandled Linux fault.
                qq.check_serial("execve process name :qqtest \n" + fault + launch + "[linux-trap] task=pool\n")
                with self.assertRaises(AssertionError) as error:
                    qq.check_serial(launch + fault + launch)
                self.assertEqual(str(error.exception), "guest failure: [linux-fault] " + detail)

    def test_repeated_runs_use_new_disks_and_keep_failures_and_timings(self):
        images = []

        def seed(source, folder):
            self.assertEqual(source, "base.img")
            self.assertFalse(any(path.exists() for path in images))
            images.append(folder / "test.img")
            images[-1].write_bytes(b"fixture")
            return images[-1]

        def boot(image, folder, online, cpus, timeout, desktop_test, **kwargs):
            self.assertEqual(image, images[-1])
            self.assertNotIn("failure", kwargs["keep_screenshots"])
            self.assertNotIn("permission-check", kwargs["keep_screenshots"])
            i = len(images)
            (folder / "serial.log").write_text("[frame-failure] count=2" if i == 3 else "normal")
            metrics = desktop_test.keywords["metrics"]
            metrics["first_panel_seconds"] = i
            if i == 2:
                raise AssertionError("timeout")
            metrics["completion_seconds"] = 10 - i

        with patch.object(qq, "seed_copy", side_effect=seed), patch.object(qq, "boot", side_effect=boot), \
                patch("builtins.print"):
            report = qq.run_all("base.img", self.output, False, 30, 4)
        self.assertEqual(len(set(images)), 4)
        self.assertEqual(report, json.loads((self.output / "result.json").read_text()))
        self.assertEqual((report["status"], report["successes"]), ("FAIL", 2))
        self.assertEqual((report["slowest_first_panel_seconds"], report["slowest_completion_seconds"]), (4, 9))
        self.assertEqual(report["runs"][1]["error"], "timeout")
        self.assertEqual(report["runs"][1]["first_panel_seconds"], 2)
        self.assertIn("[frame-failure]", report["runs"][2]["error"])
        for record in report["runs"]:
            path = self.output / f"run-{record['run']:02d}" / "result.json"
            self.assertEqual(json.loads(path.read_text()), record)

    def test_single_run_and_cli_failure(self):
        target = self.output / "results"
        with patch.object(sys, "argv", ["run_qq_qemu.py", "--output", str(target)]), \
                patch.dict(os.environ), patch.object(qq, "require_unlocked"), \
                patch.object(qq, "seed_copy", side_effect=ValueError("wrong package")), \
                patch("builtins.print"), self.assertRaises(SystemExit) as failure:
            qq.main()
        self.assertNotEqual(failure.exception.code, 0)
        report = json.loads((target / "result.json").read_text())
        self.assertEqual(report["runs"][0]["error"], "wrong package")
        self.assertIsNone(report["slowest_completion_seconds"])
        self.assertFalse((target / "run-01").exists())

    def test_shared_boot_only_double_clicks_once_and_excludes_sensitive_screenshots(self):
        vm = Mock()
        process = Mock(returncode=0)
        process.poll.return_value = None
        vm.screenshot.side_effect = lambda name: vm.runtime / (name + ".ppm")

        def create_vm(runtime):
            vm.runtime = runtime
            (runtime / "permission-check.png").write_bytes(b"not for export")
            (runtime / "serial.log").write_text("test")
            return vm

        def fail(*args):
            raise AssertionError("no account panel")

        command = lambda *args: ["qemu", "-smp", "1", "-display", "gtk", "-monitor", "stdio"]
        with patch.object(wine, "TerminalVM", side_effect=create_vm), patch.object(wine, "GuestExt4"), \
                patch.object(wine.subprocess, "Popen", return_value=process), patch.object(wine.time, "sleep"), \
                patch.object(wine, "read_ppm", return_value=(1280, 768, b"\xff" * (1280 * 768 * 3))), \
                self.assertRaisesRegex(AssertionError, "no account"):
            wine.boot("fixture.img", self.output, True, 4, 30, desktop_test=fail,
                      command_factory=command, keep_screenshots={"login", "desktop"})
        self.assertEqual(vm.click.call_args_list, [call(210, 180), call(1175, 287, double=True)])
        self.assertNotIn(call("failure"), vm.screenshot.call_args_list)
        self.assertFalse((self.output / "permission-check.png").exists())
        self.assertTrue((self.output / "serial.log").is_file())


if __name__ == "__main__":
    unittest.main()
