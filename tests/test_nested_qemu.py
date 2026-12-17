"""Check nested QEMU evidence without building images or starting either VM."""
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import call, patch

import run_nested_qemu as nested


VERIFIED = "Bound root descriptor and ESP kernel verified."
MOUNTED = "Mount bound ext4 root OK"
LOGIN = "Creating User Process. Process Name: login"
DESKTOP = "graphics: desktop launch pid=17"
DOCK = "graphics: dock launch attempt=1 pid=18"


class NestedEvidenceTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="nested-evidence-")
        self.addCleanup(work.cleanup)
        self.output = Path(work.name)
        self.token = "current-run"
        self.write("done.txt", "NESTED_DONE current-run")
        self.write("version.txt", "QEMU emulator version 10.2.1")
        self.write("accel.txt", "Accelerators supported in QEMU binary:", "tcg")
        self.write("machine.txt", "Supported machines are:", "q35  Standard PC (Q35 + ICH9, 2009)")
        for stage in ("version", "accel", "machine"):
            self.write(stage + ".status", "0")

    def write(self, name, *lines):
        (self.output / name).write_text("\n".join(lines) + "\n")

    def tcg(self):
        self.write("tcg.status", "85")  # isa-debug-exit encodes (0x2a << 1) | 1.
        self.write("tcg.log", "NESTED_TCG current-run")

    def boot(self, *after_login):
        self.tcg()
        self.write("boot.status", "0")
        self.write("inner-serial.log", VERIFIED, MOUNTED, LOGIN, *after_login)

    def verify(self, mode):
        nested.verify(self.output, self.token, mode)

    def test_stop_after_requested_probe(self):
        with patch.object(nested, "verify_frame") as frame:
            self.verify("version")
            self.tcg()
            self.verify("tcg")
            frame.assert_not_called()

    def test_existing_directory_is_never_rebuilt_or_run_as_an_unverified_demo(self):
        image = self.output / "outer.img"
        image.write_bytes(b"existing disk")
        for mode, report in (("demo", "{}"), ("run", "{}"), ("run", '{"status":"PASS","mode":"gui"}')):
            self.write("result.json", report)
            with self.subTest(mode=mode), patch("sys.stderr", new=io.StringIO()), \
                    patch("sys.argv", ["test", "--mode", mode, "--output", str(self.output)]), \
                    patch.object(nested, "stage_images") as stage, patch.object(nested.subprocess, "run") as run:
                with self.assertRaises(SystemExit) as rejected:
                    nested.main()
                self.assertEqual(rejected.exception.code, 2)
                stage.assert_not_called()
                run.assert_not_called()
                self.assertEqual(image.read_bytes(), b"existing disk")

    def test_version_requires_emulator_and_exact_capability_names(self):
        for name, text in (("version.txt", "unknown"), ("accel.txt", "tcg-disabled"),
                           ("machine.txt", "pc-q35-10.2  Standard PC")):
            path = self.output / name
            original = path.read_text()
            with self.subTest(name=name), self.assertRaises(AssertionError):
                self.write(name, text)
                self.verify("version")
            path.write_text(original)

    def test_reject_stale_completion_and_firmware_independently(self):
        self.tcg()
        self.write("done.txt", "NESTED_DONE old-run")
        with self.assertRaisesRegex(AssertionError, "completion marker"):
            self.verify("tcg")
        self.write("done.txt", "NESTED_DONE current-run")
        self.write("tcg.log", "NESTED_TCG old-run")
        with self.assertRaisesRegex(AssertionError, "firmware"):
            self.verify("tcg")

    def test_each_stage_requires_its_own_exit_status(self):
        self.boot()
        for stage in ("version", "accel", "machine", "tcg", "boot"):
            with self.subTest(stage=stage):
                self.write(stage + ".status", "0" if stage == "tcg" else "7")
                self.write(stage + ".stderr", "probe error")
                with self.assertRaisesRegex(AssertionError, stage + " failed: probe error"):
                    self.verify("boot")
                self.write(stage + ".status", "85" if stage == "tcg" else "0")

    def test_boot_requires_ordered_milestones_and_no_fault(self):
        self.boot()
        for lines in ((MOUNTED, VERIFIED, LOGIN), (VERIFIED, LOGIN, MOUNTED),
                      (VERIFIED, MOUNTED), (VERIFIED, MOUNTED, LOGIN, "Kernel Panic")):
            self.write("inner-serial.log", *lines)
            with self.subTest(lines=lines), patch.object(nested, "verify_frame") as frame:
                with self.assertRaises(AssertionError):
                    self.verify("boot")
                frame.assert_not_called()

    def test_login_process_without_a_screenshot_is_insufficient(self):
        self.boot(DESKTOP, DOCK)
        for mode in ("boot", "desktop"):
            with self.subTest(mode=mode), self.assertRaisesRegex(FileNotFoundError, "login.ppm"):
                self.verify(mode)

    def test_boot_checks_first_run_form_and_desktop_checks_password_then_desktop(self):
        self.boot()
        with patch.object(nested, "verify_frame") as frame:
            self.verify("boot")
            frame.assert_called_once_with(self.output, "login", True)
        self.boot(DESKTOP, DOCK)
        with patch.object(nested, "verify_frame") as frame:
            self.verify("desktop")
            self.assertEqual(frame.call_args_list, [call(self.output, "login", False), call(self.output, "desktop")])

    def test_desktop_and_dock_must_both_follow_login(self):
        self.boot()
        for early, late in ((DESKTOP, DOCK), (DOCK, DESKTOP)):
            self.write("inner-serial.log", VERIFIED, MOUNTED, early, LOGIN, late)
            with self.subTest(early=early), patch.object(nested, "verify_frame"), self.assertRaises(AssertionError):
                self.verify("desktop")

    def test_gui_requires_visible_login_and_desktop_in_the_same_outer_window(self):
        self.write("serial.log", "X11_NATIVE_READY", "execve process name :qemu-system-x86_64",
                   "WAYLAND_NATIVE_WINDOW")
        data = {}
        for name, color in (("login", b"\x14\x23\x32"), ("desktop", b"\x15\x8d\xfa")):
            data[name + ".ppm"] = color * (1280 * 768)
            screen = bytearray(1280 * 768 * 3)
            for y in range(155, 155 + 384):
                offset = (y * 1280 + 44) * 3
                screen[offset:offset + 640 * 3] = color * 640
            data["nested-" + name + ".ppm"] = screen
        with patch.object(nested, "read_ppm", side_effect=lambda path: (1280, 768, data[path.name])):
            nested.verify_window(self.output)
            for stale in (data["nested-login.ppm"], bytes(1280 * 768 * 3)):
                data["nested-desktop.ppm"] = stale
                with self.assertRaisesRegex(AssertionError, "outer SDL window"):
                    nested.verify_window(self.output)


if __name__ == "__main__":
    unittest.main()
