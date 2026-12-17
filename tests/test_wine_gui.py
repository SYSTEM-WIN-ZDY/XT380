# SPDX-License-Identifier: Apache-2.0
"""Run the desktop and console Wine scripts with a private home and recording executables."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1] / "tools"
BOOT = ["wine64", "wineboot.exe", "-i"]
FRESH = ["wine64", r"C:\windows\system32\cmd.exe", "/d", "/c", "exit", "0"]
PRESTART = ["wineserver64", "-p2"]
WAIT = ["wineserver64", "-w"]

# Only the guest's filesystem tools and Wine binaries are replaced. The actual
# Bash scripts decide when to copy zlib, initialize the prefix and run the app.
STUB = r'''
import json, os, shutil, sys
from pathlib import Path

env = os.environ
root = Path(env["TEST_ROOT"])
tool, args = Path(sys.argv[0]).name, sys.argv[1:]
if tool == "busybox":
    target = Path(args[-1])
    assert target.resolve().is_relative_to(root)
    if args[:-1] == ["mkdir", "-m", "700"]:
        target.mkdir(mode=0o700)
    elif args[:-1] == ["mkdir", "-p"]:
        target.mkdir(parents=True, exist_ok=True)
    elif args[0] == "cp" and len(args) == 3:
        assert Path(args[1]).resolve().is_relative_to(root)
        shutil.copy(args[1], target)
    else:
        sys.exit(100)
    sys.exit(0)

with (root / "calls").open("a") as stream:
    keys = ("DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "LD_LIBRARY_PATH", "WINEARCH", "WINEPREFIX")
    print(json.dumps({"argv": [tool, *args], "cwd": os.getcwd(), **{k: env.get(k) for k in keys}}), file=stream)
if tool == "wineserver64":
    assert args in (["-w"], ["-p2"])
    sys.exit(int(env.get("WAIT_STATUS" if args == ["-w"] else "PRESTART_STATUS", 0)))
if args not in (["wineboot.exe", "-i"], [r"C:\windows\system32\cmd.exe", "/d", "/c", "exit", "0"]):
    sys.exit(int(env.get("APP_STATUS", 0)))
if env.get("BOOT_STATUS") and not (root / "attempted").exists():
    (root / "attempted").touch()
    print(env.get("BOOT_MESSAGE", "initialization failed"), file=sys.stderr)
    sys.exit(int(env["BOOT_STATUS"]))

prefix = Path(env["WINEPREFIX"])
assert prefix.resolve().is_relative_to(root)
system = prefix / "drive_c/windows/system32"
assert (system / "zlib1.dll").read_bytes() == b"staged zlib"
(system / "kernel32.dll").write_bytes(b"initialized")
if not env.get("DEFER_REGISTRY"):
    for path in (prefix / "system.reg", prefix / "user.reg"):
        path.write_bytes(b"initialized")
(prefix / "dosdevices").mkdir(exist_ok=True)
drive = prefix / "dosdevices/c:"
if not drive.is_symlink():
    drive.symlink_to("../drive_c")
if not env.get("INCOMPLETE"):
    (prefix / ".update-timestamp").write_bytes(b"123\n")
'''


class WineGuiTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="xj380-wine-gui-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name).resolve()
        self.home = self.root / "home with spaces"
        self.home.mkdir()
        self.prefix = self.home / "wine-data/prefix"
        self.exe = self.root / "测试 $(touch injected); 'a b'.EXE"
        self.exe.write_bytes(b"fixture")
        self.auth = self.root / "private Xauthority"
        self.auth.touch()
        self.env = {"TEST_ROOT": str(self.root), "HOME": str(self.home), "DISPLAY": ":27",
                    "XAUTHORITY": str(self.auth), "WAYLAND_DISPLAY": "wayland-0",
                    "LD_LIBRARY_PATH": str(self.root / "ignored"), "PATH": "/usr/bin:/bin"}
        self.gui = self.root / "usr/bin/xj380-wine"
        self.console = self.root / "apps/wine-tests/console.sh"
        for name, path in (("wine_console.sh", self.console), ("wine_gui.sh", self.gui)):
            path.parent.mkdir(parents=True)
            script = (TOOLS / name).read_text()
            for guest in ("/apps/", "/usr/lib/"):
                script = script.replace(guest, '"$TEST_ROOT"' + guest)
            path.write_text(script)
        for name in ("usr/lib/wine/wine64", "usr/lib/wine/wineserver64", "apps/busybox/busybox"):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f"#!{sys.executable}\n" + STUB)
            path.chmod(0o700)
        self.zlib = self.root / "usr/lib/x86_64-linux-gnu/wine/x86_64-windows/zlib1.dll"
        self.zlib.parent.mkdir(parents=True)
        self.zlib.write_bytes(b"staged zlib")

    def bash(self, *args, **overrides):
        return subprocess.run(["/usr/bin/bash", "--noprofile", "--norc", *args],
                              cwd=self.root, env={**self.env, **overrides},
                              capture_output=True, text=True, timeout=10)

    def calls(self):
        path = self.root / "calls"
        return [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []

    def test_gui_preserves_session_and_literal_arguments_and_reuses_prefix(self):
        args = [str(self.exe), "文 档", "", "$HOME", "*", "--option", "a\nb", "$(touch injected)"]
        app = ["wine64", *args]
        first = self.bash(self.gui, *args, APP_STATUS="42")
        self.assertEqual(first.returncode, 42, first.stderr)
        self.assertEqual([c["argv"] for c in self.calls()], [PRESTART, FRESH, app])
        self.assertEqual(self.prefix.parent.stat().st_mode & 0o777, 0o700)
        (self.prefix / "user.reg").write_bytes(b"user settings")
        again = self.bash(self.gui, *args)
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertEqual([c["argv"] for c in self.calls()], [PRESTART, FRESH, app, app])
        self.assertEqual((self.prefix / "user.reg").read_bytes(), b"user settings")
        self.assertFalse((self.root / "injected").exists())
        for call in self.calls():
            self.assertEqual(call["cwd"], str(self.root))
            self.assertEqual(call["DISPLAY"], self.env["DISPLAY"])
            self.assertEqual(call["XAUTHORITY"], str(self.auth))
            self.assertIsNone(call["WAYLAND_DISPLAY"])
            self.assertIsNone(call["LD_LIBRARY_PATH"])
            self.assertEqual(call["WINEPREFIX"], str(self.prefix))
            self.assertEqual(call["WINEARCH"], "win64")

    def test_console_drops_desktop_environment(self):
        result = self.bash("-c", '. "$1" && "$WINELOADER" cmd.exe', "console", self.console)
        self.assertEqual(result.returncode, 0, result.stderr)
        call, = self.calls()
        self.assertEqual(call["argv"], ["wine64", "cmd.exe"])
        for key in ("DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "LD_LIBRARY_PATH"):
            self.assertIsNone(call[key])

    def test_explicit_console_init_always_runs_wineboot(self):
        for _ in range(2):
            result = self.bash("-c", '. "$1" && wine_init', "console", self.console)
            self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([c["argv"] for c in self.calls()], [BOOT, BOOT])

    def test_reject_invalid_session_or_program_before_creating_prefix(self):
        for key, value in (("DISPLAY", ""), ("XAUTHORITY", ""), ("HOME", "relative")):
            with self.subTest(key=key):
                self.assertNotEqual(self.bash(self.gui, self.exe, **{key: value}).returncode, 0)
        for args in ([], [self.exe.name], [self.root / "missing.exe"], [self.home]):
            with self.subTest(args=args):
                self.assertNotEqual(self.bash(self.gui, *args).returncode, 0)
        self.assertFalse(self.prefix.parent.exists())
        self.assertEqual(self.calls(), [])

    def test_incomplete_prefix_is_repaired(self):
        self.assertEqual(self.bash(self.gui, self.exe).returncode, 0)
        (self.prefix / "drive_c/windows/system32/kernel32.dll").unlink()
        result = self.bash(self.gui, self.exe)
        self.assertEqual(result.returncode, 0, result.stderr)
        app = ["wine64", str(self.exe)]
        self.assertEqual([c["argv"] for c in self.calls()], [PRESTART, FRESH, app, BOOT, app])

    def test_new_prefix_requires_installed_files_before_launch(self):
        failed = self.bash(self.gui, self.exe, INCOMPLETE="1")
        self.assertNotEqual(failed.returncode, 0)
        self.assertEqual([c["argv"] for c in self.calls()], [PRESTART, FRESH])
        repaired = self.bash(self.gui, self.exe)
        self.assertEqual(repaired.returncode, 0, repaired.stderr)
        self.assertEqual([c["argv"] for c in self.calls()], [PRESTART, FRESH, BOOT, ["wine64", str(self.exe)]])

    def test_new_prefix_failure_is_not_an_application_retry(self):
        failed = self.bash(self.gui, self.exe, BOOT_STATUS="53", BOOT_MESSAGE="DLL missing")
        self.assertEqual(failed.returncode, 53)
        self.assertEqual([c["argv"] for c in self.calls()], [PRESTART, FRESH])
        self.assertIn("DLL missing", (self.prefix.parent / "wineboot.log").read_text())

    def test_application_status_53_never_retries_application(self):
        result = self.bash(self.gui, self.exe, APP_STATUS="53")
        self.assertEqual(result.returncode, 53)
        self.assertEqual([c["argv"] for c in self.calls()], [PRESTART, FRESH, ["wine64", str(self.exe)]])

    def test_existing_server_during_prestart_does_not_skip_bootstrap(self):
        result = self.bash(self.gui, self.exe, PRESTART_STATUS="2")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([c["argv"] for c in self.calls()], [PRESTART, FRESH, ["wine64", str(self.exe)]])

    def test_new_prefix_can_launch_before_server_flushes_registry(self):
        result = self.bash(self.gui, self.exe, DEFER_REGISTRY="1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((self.prefix / "system.reg").exists())
        self.assertEqual([c["argv"] for c in self.calls()], [PRESTART, FRESH, ["wine64", str(self.exe)]])

    def test_reject_redirected_c_drive_before_repair(self):
        drive = self.prefix / "dosdevices/c:"
        drive.parent.mkdir(parents=True)
        drive.symlink_to(self.home)
        result = self.bash(self.gui, self.exe)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.calls(), [])

    def test_failed_copy_or_initialization_does_not_launch_app(self):
        self.zlib.unlink()
        self.assertNotEqual(self.bash(self.gui, self.exe).returncode, 0)
        self.assertEqual(self.calls(), [])
        self.zlib.write_bytes(b"staged zlib")
        failed = self.bash(self.gui, self.exe, BOOT_STATUS="53")
        self.assertEqual(failed.returncode, 53, failed.stderr)
        self.assertEqual([c["argv"] for c in self.calls()], [BOOT])
        self.assertIn("initialization failed", (self.prefix.parent / "wineboot.log").read_text())

    def test_slow_boot_waits_for_server_before_retrying(self):
        result = self.bash(self.gui, self.exe, BOOT_STATUS="53", BOOT_MESSAGE="boot event wait timed out")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([c["argv"] for c in self.calls()], [PRESTART, FRESH, WAIT, BOOT, ["wine64", str(self.exe)]])

    def test_failed_server_wait_stops_initialization(self):
        result = self.bash(self.gui, self.exe, BOOT_STATUS="53", BOOT_MESSAGE="boot event wait timed out",
                           WAIT_STATUS="17")
        self.assertEqual(result.returncode, 17, result.stderr)
        self.assertEqual([c["argv"] for c in self.calls()], [PRESTART, FRESH, WAIT])

    def test_reject_redirected_prefix_and_bootstrap_files(self):
        outside = self.root / "outside"
        outside.mkdir()
        protected = outside / "protected"
        protected.write_bytes(b"unchanged")
        system = "wine-data/prefix/drive_c/windows/system32"
        paths = ["wine-data", "wine-data/prefix", "wine-data/prefix/drive_c",
                 "wine-data/prefix/drive_c/windows", system, system + "/zlib1.dll", "wine-data/wineboot.log",
                 "wine-data/prefix/dosdevices"]
        for index, name in enumerate(paths):
            with self.subTest(name=name):
                home = self.root / f"home{index}"
                link = home / name
                link.parent.mkdir(parents=True)
                link.symlink_to(protected if name.endswith((".dll", ".log")) else outside)
                result = self.bash(self.gui, self.exe, HOME=str(home))
                self.assertNotEqual(result.returncode, 0)
                self.assertTrue(link.is_symlink())
                self.assertEqual(self.calls(), [])
                self.assertEqual(list(outside.iterdir()), [protected])
                self.assertEqual(protected.read_bytes(), b"unchanged")


if __name__ == "__main__":
    unittest.main()
