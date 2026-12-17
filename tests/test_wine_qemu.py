# SPDX-License-Identifier: Apache-2.0
"""Check Wine acceptance evidence and guest polling without starting a VM."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from unittest.mock import Mock, patch

import run_wine_qemu as wine
import run_wine_gui_qemu as gui
import run_wine_startup_qemu as startup


class WineEvidenceTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="wine-evidence-")
        self.addCleanup(temporary.cleanup)
        self.output = Path(temporary.name)
        self.result = {"token": "current-run", "repeats": 2, "cpus": 1}
        self.abi = b"".join(f"WINE_ABI_PASS {case}\n".encode() for case in wine.CASES) + b"WINE_ABI_DONE failed=0\n"
        self.files = {
            "wine-done": b"WINE_DONE current-run\n",
            "prefix.status": b"ready\n",
            "abi.out": self.abi,
            "cmd.out": b"XJ380_CMD_OK\r\n",
            "cmd.err": b"",
            "loader.out": b"wine-10.0 (Debian 10.0~repack-6)\n",
            "server.err": b"Wine 10.0\n",
            "server.out": b"",
            **{label + ".status": b"0\n" for label in ("abi", "loader", "server", "init", "cmd", "wait")},
            **{f"hello-{i}.status": b"42\n" for i in (1, 2)},
            **{f"hello-{i}.out": b"XJ380_WINE_OK\r\n" for i in (1, 2)},
            **{f"hello-{i}.err": b"" for i in (1, 2)},
        }

    def write(self):
        for name, data in self.files.items():
            (self.output / name).write_bytes(data)

    def verify(self):
        wine.verify(self.output, self.result["repeats"], self.result["token"])

    def test_startup_includes_prestart_and_requires_a_new_server_on_reopen(self):
        loader = "execve process name :wine64 \n"
        server = "execve process name :wineserver64 \n"
        frame = "WAYLAND_FRAME surface=7 size=721x512 center=0 presented=1\n"
        closed = "WAYLAND_WINDOW_FRAMES surface=7 frames=1\ntask: Process wineserver64 exit with code 0.\n"
        disk = Mock()
        disk.read_file.return_value = b"WINE REGISTRY Version 2\n"

        def run(reopen):
            vm = Mock()
            vm.serial.return_value = ""
            vm.monitor.side_effect = ["system: rd_operations=36 wr_operations=5\r\nide2-cd0: rd_operations=0\r\n",
                                      "system: rd_operations=40 wr_operations=8\r\n",
                                      "system: rd_operations=48 wr_operations=9\r\n"]
            updates = iter([server + loader[:8], loader[8:] + loader + frame + server, closed, "", reopen, ""])

            def healthy():
                vm.serial.return_value += next(updates)
                return vm.serial()

            vm.healthy.side_effect = healthy
            with patch.object(startup, "time") as clock, patch("builtins.print"):
                clock.monotonic.side_effect = lambda: vm.healthy.call_count
                return startup.measure(vm, disk, "", 60)

        result = run(loader + server + frame)
        self.assertEqual(result["fresh_prefix_seconds"], 1)
        self.assertEqual(result["close_to_server_exit_seconds"], 2)
        self.assertEqual(result["exec_counts"]["fresh-prefix"], {"wine64": 2, "wineserver64": 1})
        self.assertEqual(result["exec_counts"]["existing-prefix"], {"wine64": 1, "wineserver64": 1})
        self.assertEqual(result["exec_timeline"]["fresh-prefix"], [
            {"exe": "wineserver64", "seconds": 0}, {"exe": "wine64", "seconds": 1},
            {"exe": "wine64", "seconds": 1}])
        self.assertEqual(result["exec_timeline"]["existing-prefix"],
                         [{"exe": "wine64", "seconds": 0}, {"exe": "wineserver64", "seconds": 0}])
        self.assertEqual(result["system_disk"]["fresh-prefix"], {"rd_operations": 36, "wr_operations": 5})
        self.assertEqual(result["system_disk"]["server-exit"], {"rd_operations": 40, "wr_operations": 8})
        self.assertEqual(result["system_disk"]["existing-prefix"], {"rd_operations": 48, "wr_operations": 9})
        with self.assertRaisesRegex(AssertionError, "existing-prefix"):
            run(loader + frame)

    def test_read_bandwidth_limit_only_changes_system_drive_when_requested(self):
        args = ["qemu", "-drive", "id=system2,file=other", "-drive", "id=system,file=disk,cache=writeback"]
        with patch.object(startup.build, "wine_qemu_command", side_effect=lambda *_: args.copy()):
            self.assertEqual(startup.startup_command("image", "log", 0), args)
            self.assertEqual(startup.startup_command("image", "log", 128),
                             args[:-1] + [args[-1] + ",bps_rd=134217728"])
            args.pop()
            with self.assertRaisesRegex(ValueError, "system drive"):
                startup.startup_command("image", "log", 128)

    def test_disk_stats_select_only_the_system_drive_and_available_counters(self):
        report = ("(qemu) info blockstats\r\nother: rd_bytes=44 flush_operations=21\r\n"
                  "system: rd_bytes=4294967296 wr_bytes=0 rd_total_time_ns=105 wr_merged=3\r\n"
                  "ide2-cd0: rd_bytes=0 wr_bytes=0\r\n(qemu) ")
        self.assertEqual(startup.system_disk_stats(report),
                         {"rd_bytes": 4294967296, "wr_bytes": 0, "rd_total_time_ns": 105})
        flushes = "system: flush_operations=57 flush_total_time_ns=6934257820 wr_operations=180"
        self.assertEqual(startup.system_disk_stats(flushes),
                         {"flush_operations": 57, "flush_total_time_ns": 6934257820, "wr_operations": 180})
        self.assertEqual(startup.system_disk_stats("ide2-cd0: rd_operations=0"), {})

    def test_registered_system_fonts_use_external_paths_and_deduplicate_aliases(self):
        data = br'''[Software\\Wine\\Fonts\\External Fonts] 100
"Normal"="Z:\\system\\resources\\font\\XJ380F.ttf"
"@Normal"="Z:\\system\\resources\\font\\XJ380F.ttf"
"Bundled"="Z:\\usr\\share\\wine\\fonts\\tahoma.ttf"
"Nested"="Z:\\system\\resources\\font\\other\\XJ380B.ttf"
"Mono"="Z:\\system\\resources\\font\\XJ380C.ttf"
[Software\\Wine\\Other] 123
"Light"="Z:\\system\\resources\\font\\XJ380L.ttf"
'''
        self.assertEqual(startup.registered_system_fonts(data.replace(b"\n", b"\r\n")),
                         ["XJ380C.ttf", "XJ380F.ttf"])

    def test_gui_exercises_the_installed_folder_without_an_autostart_script(self):
        (self.output / "system/config").mkdir(parents=True)
        gui.seed(self.output)
        home = self.output / wine.HOME[1:]
        self.assertEqual((home / "note.txt").read_bytes(), gui.INITIAL)
        self.assertFalse((home / ".bashrc").exists())
        self.assertEqual(list((home / "desktop").iterdir()), [])
        self.assertIn(b"Windows.jlo\0", (home / "desktop_icons.dat").read_bytes())

    def test_gui_requires_file_manager_to_launch_the_named_exe_via_wine(self):
        steps = ["Process Name: fmanager", "fpath=/apps/system/linux-gui/linux-gui.elf",
                 "argv[3]=/usr/bin/xj380-wine", "argv[4]=/apps/Windows/Notepad.exe",
                 "X11_NATIVE_READY", "execve process name :wine64 "]
        gui.launch_evidence("\n".join(steps))
        for missing in steps:
            with self.subTest(missing=missing), self.assertRaises(AssertionError):
                gui.launch_evidence("\n".join(s for s in steps if s != missing))
        with self.assertRaises(AssertionError):
            gui.launch_evidence("\n".join(reversed(steps)))

    def test_open_dialog_waits_for_the_field_and_button_to_be_painted(self):
        for x, y in ((608, 448), (704, 544)):
            pixels = bytearray(1280 * 768 * 3)
            frame = (1280, 768, pixels)
            self.assertFalse(gui.open_dialog_ready(frame))
            for row in (y, y + 22):
                offset = 3 * (row * 1280 + x)
                pixels[offset:offset + 225] = bytes((48, 150, 250)) * 75
            self.assertFalse(gui.open_dialog_ready(frame))
            offset = 3 * ((y + 11) * 1280 + x - 170)
            pixels[offset:offset + 240] = b"\xff" * 240
            self.assertTrue(gui.open_dialog_ready(frame))

    def test_complete_image_gets_only_a_fixture_on_a_private_clone(self):
        source, image = self.output / "complete.img", self.output / "test.img"
        source.write_bytes(b"packaged desktop")

        def install_fixture(target, stage, work):
            self.assertEqual(target, image)
            self.assertEqual(target.read_bytes(), source.read_bytes())
            self.assertEqual((stage / gui.DOCUMENT[1:]).read_bytes(), gui.INITIAL)
            self.assertFalse((stage / "apps/Windows").exists())
            target.write_bytes(b"seeded")

        with patch.object(gui, "seed_existing_image", side_effect=install_fixture), \
                patch.object(gui, "GuestExt4") as disk, patch.object(gui.wine, "stage_system") as stage:
            disk.return_value.__enter__.return_value.read_file.side_effect = [
                gui.INITIAL, b'{"Path": "/apps/Windows"}', b"MZ"]
            gui.clone_complete_image(source, image, self.output)
            stage.assert_not_called()
        self.assertEqual(image.read_bytes(), b"seeded")
        self.assertEqual(source.read_bytes(), b"packaged desktop")

    def test_script_uses_fresh_guest_owned_parent_for_registry_and_drives(self):
        (self.output / "system/config").mkdir(parents=True)
        wine.seed(self.output, "run123", 2)
        rc = self.output / wine.HOME[1:] / ".bashrc"
        subprocess.run(["bash", "-n", rc], check=True)
        script = rc.read_text()
        self.assertLess(script.index(". /apps/wine-tests/console.sh"), script.index("run_case init wine_init"))
        console = (wine.ROOT / "tools/wine_console.sh").read_text()
        self.assertIn('/apps/busybox/busybox mkdir -m 700 "$parent"', console)
        self.assertIn('WINEPREFIX="$HOME/wine-data/prefix"', console)
        self.assertLess(console.index("cp /usr/lib/x86_64-linux-gnu/wine/x86_64-windows/zlib1.dll"),
                        console.index('"$WINELOADER" wineboot.exe -i'))
        for name in ("system.reg", "user.reg", "dosdevices/c:"):
            self.assertIn(f'"$WINEPREFIX/{name}"', script)
        self.assertNotIn("WINE_DONE run123", script)

    def test_console_retries_only_a_recognized_boot_timeout_once(self):
        system32 = self.output / "wine-data/prefix/drive_c/windows/system32"
        system32.mkdir(parents=True)
        (system32 / "zlib1.dll").touch()
        command = r"""
            . "$1"
            loader() {
                [[ "$*" == "wineboot.exe -i" ]] || return 81
                printf 'init\n'
                if [[ -f "$HOME/attempt" ]]; then return "$RETRY"; fi
                : > "$HOME/attempt"
                printf '%s\n' "$DIAG" >&2
                return "$FIRST"
            }
            server() {
                [[ "$*" == "-w" ]] || return 82
                printf 'wait\n'
                return "$WAIT"
            }
            WINELOADER=loader WINESERVER=server
            wine_init
        """
        timeout = "0024:err:environ:run_wineboot boot event wait timed out"
        for first, diagnostic, wait, retry, expected, calls in (
            (0, "", 0, 0, 0, ["init"]),
            (53, "other DLL failure", 0, 0, 53, ["init"]),
            (1, timeout, 0, 0, 1, ["init"]),
            (53, timeout, 4, 0, 4, ["init", "wait"]),
            (53, timeout, 0, 53, 53, ["init", "wait", "init"]),
            (53, timeout, 0, 0, 0, ["init", "wait", "init"]),
        ):
            with self.subTest(first=first, diagnostic=diagnostic, wait=wait, retry=retry):
                (self.output / "attempt").unlink(missing_ok=True)
                env = dict(os.environ, HOME=str(self.output), DIAG=diagnostic, FIRST=str(first),
                           WAIT=str(wait), RETRY=str(retry))
                result = subprocess.run(["bash", "-c", command, "test", wine.ROOT / "tools/wine_console.sh"],
                                        capture_output=True, text=True, env=env, timeout=5)
                self.assertEqual(result.returncode, expected, result.stderr)
                self.assertEqual(result.stdout.splitlines(), calls)
                self.assertEqual((self.output / "wine-data/wineboot.log").read_text(), diagnostic + "\n")

    def test_guest_checks_the_actual_c_drive_link(self):
        (self.output / "system/config").mkdir(parents=True)
        wine.seed(self.output, "run123", 1)
        script = (self.output / wine.HOME[1:] / ".bashrc").read_text()
        check = script[script.index("    if [[ -s"):script.index("    printf 'WINE_DONE")]
        prefix = self.output / "test prefix"
        (prefix / "drive_c").mkdir(parents=True)
        (prefix / "dosdevices").mkdir()
        for name in ("system.reg", "user.reg"):
            (prefix / name).write_text("WINE REGISTRY Version 2\n")
        drive = prefix / "dosdevices/c:"
        for target in (None, "..", "../drive_c"):
            if target is None:
                drive.mkdir()
            else:
                drive.symlink_to(target)
            subprocess.run(["bash", "-c", check], cwd=self.output, check=True,
                           env=dict(os.environ, WINEPREFIX=str(prefix)))
            self.assertEqual((self.output / "prefix.status").exists(), target == "../drive_c")
            if target is None:
                drive.rmdir()
            else:
                drive.unlink()

    def test_pinned_versions_and_exact_completion(self):
        self.write()
        self.verify()
        (self.output / "server.err").write_bytes(b"")
        (self.output / "server.out").write_bytes(b"Wine 10.0\n")
        self.verify()
        (self.output / "server.err").write_bytes(b"Wine 10.")
        (self.output / "server.out").write_bytes(b"0\n")
        with self.assertRaisesRegex(AssertionError, "server version"):
            self.verify()

    def test_reject_invalid_status_output_and_stale_evidence(self):
        self.write()
        for name, wrong in (
            ("wine-done", b"WINE_DONE previous-run\n"),
            ("wine-done", b"WINE_DONE current-run\nWINE_DONE previous-run\n"),
            ("abi.out", self.abi + b"WINE_ABI_PASS unknown\n"),
            ("abi.out", self.abi.replace(b"WINE_ABI_PASS gs\n", b"")),
            ("abi.out", self.abi.replace(b"PASS locks", b"PASS rights")),
            ("abi.out", self.abi.replace(b"failed=0", b"failed=1")),
            ("loader.out", b"wine-10.01\n"),
            ("server.err", b"Error loading Wine 10.0\n"),
            ("prefix.status", b"incomplete\n"),
            ("cmd.out", b"XJ380_CMD_OK\nfailed\n"),
            ("cmd.err", b"009c:err:module:import_dll Library zlib1.dll not found\n"),
            ("hello-1.err", b"0180:err:module:loader_init Importing dlls for conhost.exe failed\n"),
            ("hello-1.status", b"0\n"),
            ("hello-2.status", b"42\n1\n"),
            ("hello-1.out", b"XJ380_WINE_OK\n"),
            ("hello-2.out", b"wrong\r\n"),
            *((name + ".status", b"1\n") for name in wine.CHECKS),
        ):
            with self.subTest(name=name, wrong=wrong):
                (self.output / name).write_bytes(wrong)
                with self.assertRaises(AssertionError):
                    self.verify()
                (self.output / name).write_bytes(self.files[name])
        (self.output / "hello-2.out").unlink()
        with self.assertRaisesRegex(AssertionError, "hello-2.out"):
            self.verify()
        with self.assertRaises(ValueError):
            wine.verify(self.output, 0)

    def test_partial_collection_keeps_original_boot_error(self):
        def read(path, maximum):
            self.assertTrue(path.startswith(wine.HOME + "/"))
            self.assertLessEqual(maximum, 4 * 1024 * 1024)
            if path.endswith("/init.err"):
                raise ValueError("oversized diagnostic")
            return self.files[Path(path).name]

        with patch.object(wine, "GuestExt4") as disk, patch("builtins.print"), \
                patch.object(wine, "boot", side_effect=AssertionError("timeout")):
            disk.return_value.__enter__.return_value.read_file.side_effect = read
            with self.assertRaisesRegex(AssertionError, "timeout"):
                wine.run_checks(self.output / "test.img", self.output, self.result, 10)
        self.assertEqual(self.result["collection_errors"], {"init.err": "oversized diagnostic"})
        self.assertEqual((self.output / "hello-2.status").read_bytes(), b"42\n")
        self.assertFalse((self.output / "init.err").exists())

    def test_unreadable_image_is_a_failure_even_if_the_vm_completed(self):
        with patch.object(wine, "boot"), patch.object(wine, "collect", side_effect=OSError("short read")):
            with self.assertRaisesRegex(AssertionError, "short read"):
                wine.run_checks(self.output / "test.img", self.output, self.result, 10)
        self.assertEqual(self.result["collection_errors"], {"image": "short read"})

    def test_progress_polling_backs_off_screenshots_and_times_out(self):
        vm, disk = Mock(), Mock()
        vm.healthy.return_value = ""
        vm.approve_permission.return_value = False
        disk.contains.side_effect = [False] * 15 + [True]
        with patch.object(wine, "time") as clock:
            clock.monotonic.side_effect = lambda: clock.sleep.call_count * 2
            wine.wait_done(vm, disk, "abc", 40)
            self.assertEqual(disk.contains.call_count, 16)
            disk.contains.assert_called_with(wine.HOME + "/wine-done", b"WINE_DONE abc\n")
            self.assertLessEqual(vm.approve_permission.call_count, 5)
            disk.contains.side_effect = None
            disk.contains.return_value = False
            with self.assertRaisesRegex(AssertionError, "timeout"):
                wine.wait_done(vm, disk, "abc", 4)


if __name__ == "__main__":
    unittest.main()
