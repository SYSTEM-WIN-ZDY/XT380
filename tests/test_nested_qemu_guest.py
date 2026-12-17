"""Exercise the guest script with a local stand-in, without running QEMU."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

import nested_qemu_guest as guest


class NestedGuestTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.home = Path(work.name)
        self.token = "fresh-run_17"

    def test_reset_vector_and_guest_io(self):
        guest.prepare(self.home, self.token, "tcg")
        rom = (self.home / "tcg.bin").read_bytes()
        self.assertEqual(len(rom), 65536)
        self.assertEqual(rom[-16:-11], b"\xea\x00\x00\x00\xf0")
        self.assertEqual(rom[0], 0xFA)
        output = bytearray()
        for offset in range(1, len(rom), 4):
            mov, byte, out, port = rom[offset:offset + 4]
            self.assertEqual((mov, out), (0xB0, 0xE6))
            if port == 0xF4:
                self.assertEqual((byte << 1) | 1, guest.TCG_EXIT)
                break
            self.assertEqual(port, 0xE9)
            output.append(byte)
        else:
            self.fail("firmware did not request an exit")
        self.assertEqual(output, (guest.tcg_marker(self.token) + "\n").encode())

    def test_invalid_probe_configuration(self):
        for token, mode in (("$(echo bad)", "boot"), ("", "tcg"), ("test", "unknown")):
            with self.subTest(token=token, mode=mode), self.assertRaises(ValueError):
                guest.prepare(self.home, token, mode)
        self.assertEqual(list(self.home.iterdir()), [])

    def run_script(self, mode, **env):
        guest.prepare(self.home, self.token, mode)
        script = (self.home / ("start-qemu.sh" if mode == "gui" else ".bashrc")).read_text()
        self.assertNotIn(guest.done_marker(self.token), script)
        # Restrict substitutions to this host fixture. No guest binary,
        # absolute guest path, or installed host emulator should be touched.
        script = script.replace("/users/runtimeprobe", ".").replace("/apps/qemu/qemu-system-x86_64", "./fake")
        script = script.replace("/apps/busybox/busybox", "./utility").replace("/tmp/nested-", "./nested-")
        (self.home / "session").write_text(script)
        (self.home / "utility").write_text("""#!/bin/bash
if [[ $1 == sleep ]]; then exec sleep .04; fi
if [[ $1 == stat ]]; then echo 2949136; exit 0; fi
if [[ $1 == od ]]; then echo ' 255 255 255'; exit 0; fi
exec "$@"
""")
        (self.home / "fake").write_text(r"""#!/bin/bash
[[ $LD_LIBRARY_PATH == /apps/qemu/lib ]] || exit 2
printf '%s\n' "$*" >> commands
case "$*" in
    --version) echo version ;;
    '-accel help') echo tcg ;;
    '-machine help') echo q35 ;;
    *'-debugcon file:tcg.log'*)
        printf '%s\n' "$MARKER" > tcg.log
        exit "$TCG_STATUS" ;;
    *'file=inner.img,'*)
        if [[ $BOOT_ERROR ]]; then echo failed >&2; exit 7; fi
        if [[ $* == *'-display sdl,gl=off'* ]]; then
            [[ $QEMU_MODULE_DIR == /apps/qemu/modules && $SDL_VIDEODRIVER == x11 &&
               $SDL_RENDER_DRIVER == software && $SDL_AUDIODRIVER == dummy && $DISPLAY == :5 ]] || exit 12
        fi
        serial="$*"
        serial=${serial#* -serial file:}
        serial=${serial%% *}
        echo "Creating User Process. Process Name: login" > "$serial"
        while read -r command; do
            echo "$command" >> monitor-commands
            case "$command" in
                'screendump ./nested-'*.ppm)
                    if [[ -s login.ready ]]; then
                        echo authenticated > "${command#screendump }"
                        continue
                    fi
                    echo captured > "${command#screendump }"
                    if [[ $DISPLAY ]]; then
                        echo "graphics: desktop launch pid=3" >> "$serial"
                        echo "graphics: dock launch attempt=1 pid=4" >> "$serial"
                    fi ;;
                'sendkey ret')
                    [[ $password == wine123 && -s login.ppm ]] || exit 11
                    echo "graphics: desktop launch pid=3" >> "$serial"
                    echo "graphics: dock launch attempt=1 pid=4" >> "$serial" ;;
                'sendkey '?) password+=${command#sendkey } ;;
                quit) exit 0 ;;
                *) exit 8 ;;
            esac
        done
        exit 9 ;;
    *) exit 10 ;;
esac
""")
        for name in ("fake", "utility"):
            (self.home / name).chmod(0o755)
        config = dict(PATH=os.environ["PATH"], MARKER=guest.tcg_marker(self.token), TCG_STATUS=str(guest.TCG_EXIT))
        config.update(env)
        subprocess.run(["bash", "--norc", "-c", ". ./session; . ./session; :"], cwd=self.home, env=config,
                       check=True, timeout=5)
        self.assertEqual(self.read("done.txt"), guest.done_marker(self.token))
        return self.read("commands").splitlines()

    def read(self, name):
        return (self.home / name).read_text().strip()

    def test_demo_is_interactive_and_has_no_automated_input(self):
        script = guest.demo_launcher()
        subprocess.run(["bash", "-n"], input=script, text=True, check=True)
        self.assertIn("-monitor none", script)
        self.assertIn("file=inner.img", script)
        self.assertIn("exec /apps/qemu/qemu-system-x86_64", script)
        for marker in ("@DISPLAY@", "@MONITOR@", "sendkey", "wine123", ".nested-started", "screendump", "quit"):
            self.assertNotIn(marker, script)

    def test_help_probes_only_once(self):
        self.assertEqual(self.run_script("version"), ["--version", "-accel help", "-machine help"])
        self.assertFalse((self.home / "tcg.bin").exists())
        for stage in ("version", "accel", "machine"):
            self.assertEqual(self.read(stage + ".status"), "0")
            self.assertEqual(self.read(stage + ".stderr"), "")

    def test_boot_requires_both_firmware_exit_code_and_fresh_output(self):
        self.assertEqual(len(self.run_script("boot", MARKER="NESTED_TCG stale-run")), 4)
        self.assertEqual(self.read("progress.txt"), "tcg")
        self.assertFalse((self.home / "boot.status").exists())

    def test_unexpected_firmware_exit_stops_before_boot(self):
        self.assertEqual(len(self.run_script("boot", TCG_STATUS="0")), 4)
        self.assertEqual(self.read("tcg.status"), "0")
        self.assertFalse((self.home / "boot.status").exists())

    def test_monitor_waits_for_the_inner_login_and_quits(self):
        commands = self.run_script("boot")
        self.assertEqual(len(commands), 5)
        self.assertIn("-accel tcg,thread=single,tb-size=64", commands[-1])
        self.assertIn("-serial file:./nested-" + self.token + ".log", commands[-1])
        self.assertIn("aio=threads", commands[-1])
        self.assertEqual(self.read("login.ppm"), "captured")
        self.assertEqual(self.read("boot.status"), "0")
        self.assertEqual(self.read("monitor.stderr"), "")

    def test_monitor_releases_pipe_if_emulator_exits_early(self):
        self.run_script("boot", BOOT_ERROR="1")
        self.assertEqual(self.read("boot.status"), "7")
        self.assertEqual(self.read("boot.stderr"), "failed")
        self.assertFalse((self.home / "login.ppm").exists())

    def test_desktop_paces_input_and_keeps_both_frames(self):
        self.run_script("desktop")
        self.assertEqual(self.read("monitor-commands").splitlines(), [
            f"screendump ./nested-{self.token}.ppm", *("sendkey " + key for key in "wine123"), "sendkey ret",
            f"screendump ./nested-{self.token}.ppm", "quit"])
        self.assertEqual(self.read("login.ppm"), "captured")
        self.assertEqual(self.read("desktop.ppm"), "authenticated")
        self.assertEqual(self.read("boot.status"), "0")
        self.assertEqual(self.read("monitor.stderr"), "")

    def test_graphical_session_inherits_display_and_loads_the_sdl_module(self):
        commands = self.run_script("gui", DISPLAY=":5")
        self.assertIn("-display sdl,gl=off -audio none", commands[-1])
        self.assertNotIn("sendkey", self.read("monitor-commands"))
        self.assertIn("-display none", commands[-2])
        self.assertEqual(self.read("desktop.ppm"), "authenticated")
        self.assertEqual(self.read("boot.status"), "0")


if __name__ == "__main__":
    unittest.main()
