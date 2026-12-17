# SPDX-License-Identifier: Apache-2.0
"""Check host audio discovery, real-output failure detection and launch propagation."""
import contextlib
import io
import json
import os
from pathlib import Path
import shlex
import signal
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from tools import ninja_build as build


class AudioDiscoveryTests(unittest.TestCase):
    def test_hda_codec_capability_and_override(self):
        for output, expected in (("  use-timer=<bool>\n", "hda-output,use-timer=off"),
                                 ("  audiodev=<str>\n", "hda-output")):
            with self.subTest(output=output), patch.dict(os.environ, {}, clear=True), \
                 patch.object(build.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, output, "")):
                self.assertEqual(build.qemu_hda_codec(), expected)
        with patch.dict(os.environ, {"HDA_CODEC": "hda-duplex"}, clear=True), \
             patch.object(build.subprocess, "run") as execute:
            self.assertEqual(build.qemu_hda_codec(), "hda-duplex")
            execute.assert_not_called()

    def candidates(self, drivers, environment=None, sockets=()):
        with patch.dict(os.environ, environment or {}, clear=True), \
             patch.object(Path, "is_socket", lambda path: str(path) in sockets):
            return build.qemu_audio_candidates(set(drivers))

    def test_explicit_server_precedes_discovered_wslg_and_user_sockets(self):
        candidates = self.candidates({"pa", "sdl", "pipewire"},
                                     {"PULSE_SERVER": "tcp:audio-host", "XDG_RUNTIME_DIR": "/tmp/session"},
                                     {"/mnt/wslg/PulseServer", "/tmp/session/pulse/native"})
        self.assertEqual([backend for backend, _ in candidates[:4]],
                         ["pa,server=tcp:audio-host", "pa,server=unix:/mnt/wslg/PulseServer",
                          "pa,server=unix:/tmp/session/pulse/native", "pipewire"])

    def test_missing_environment_still_discovers_wslg(self):
        candidates = self.candidates({"pa", "sdl"}, sockets={"/mnt/wslg/PulseServer"})
        self.assertEqual(candidates[0], ("pa,server=unix:/mnt/wslg/PulseServer", {}))
        self.assertIn((build.SDL_AUDIO_BACKEND, {"SDL_AUDIODRIVER": "pulseaudio",
                                               "PULSE_SERVER": "unix:/mnt/wslg/PulseServer"}), candidates)

    def test_inaccessible_runtime_socket_does_not_hide_wslg(self):
        with patch.dict(os.environ, {}, clear=True), \
             patch.object(Path, "is_socket", side_effect=[True, PermissionError("private runtime directory")]):
            candidates = build.qemu_audio_candidates({"pa"})
        self.assertEqual(candidates, [("pa,server=unix:/mnt/wslg/PulseServer", {}), ("pa", {})])

    def test_discovered_socket_does_not_hide_default_pulse_client_configuration(self):
        candidates = self.candidates({"pa"}, sockets={"/mnt/wslg/PulseServer"})
        self.assertEqual(candidates, [("pa,server=unix:/mnt/wslg/PulseServer", {}), ("pa", {})])

    def test_explicit_sdl_pulse_driver_can_still_use_discovered_socket(self):
        candidates = self.candidates({"sdl"}, {"SDL_AUDIODRIVER": "pulseaudio"}, {"/mnt/wslg/PulseServer"})
        self.assertEqual(candidates[0], (build.SDL_AUDIO_BACKEND,
                                       {"SDL_AUDIODRIVER": "pulseaudio", "PULSE_SERVER": "unix:/mnt/wslg/PulseServer"}))

    def test_only_compiled_backends_are_tried_and_silent_backends_are_excluded(self):
        candidates = self.candidates({"sdl", "none", "wav", "dbus", "spice"},
                                     {"PULSE_SERVER": "unix:/some/socket"})
        self.assertTrue(candidates)
        self.assertTrue(all(backend == build.SDL_AUDIO_BACKEND for backend, _ in candidates))
        self.assertEqual(self.candidates({"none", "wav", "dbus", "spice"}), [])

    def test_explicit_sdl_driver_is_respected(self):
        candidates = self.candidates({"sdl"}, {"SDL_AUDIODRIVER": "alsa", "PULSE_SERVER": "tcp:host"})
        self.assertEqual(candidates, [(build.SDL_AUDIO_BACKEND, {})])

    def test_server_is_deduplicated_and_qemu_commas_are_escaped(self):
        candidates = self.candidates({"pa"}, {"PULSE_SERVER": "unix:/mnt/wslg/PulseServer"},
                                     {"/mnt/wslg/PulseServer"})
        self.assertEqual(candidates, [("pa,server=unix:/mnt/wslg/PulseServer", {})])
        candidates = self.candidates({"pa"}, {"PULSE_SERVER": "unix:/tmp/sound,server"})
        self.assertEqual(candidates, [("pa,server=unix:/tmp/sound,,server", {})])

    def test_driver_listing_uses_qemu_capabilities(self):
        completed = subprocess.CompletedProcess([], 0, "Available audio drivers:\nnone\npa\nsdl\nwav\n", "")
        with patch.dict(os.environ, {"SUDO": "0"}, clear=True), \
             patch.object(build.subprocess, "run", return_value=completed) as execute:
            self.assertEqual(build.qemu_audio_drivers(), {"none", "pa", "sdl", "wav"})
        self.assertEqual(execute.call_args.args[0], ["qemu-system-x86_64", "-audiodev", "help"])

    def test_sudo_authentication_precedes_the_timed_driver_query(self):
        completed = subprocess.CompletedProcess([], 0, "Available audio drivers:\npa\nsdl\n", "")
        with patch.dict(os.environ, {"SUDO": "1"}, clear=True), \
             patch.object(build.subprocess, "run", side_effect=[
                 subprocess.CompletedProcess(["sudo", "-v"], 0), completed]) as execute:
            self.assertEqual(build.qemu_audio_drivers(), {"pa", "sdl"})
        authentication, query = execute.call_args_list
        self.assertEqual(authentication.args[0], ["sudo", "-v"])
        for key in ("timeout", "capture_output", "stdin", "stdout", "stderr"):
            self.assertNotIn(key, authentication.kwargs)
        self.assertTrue(authentication.kwargs["check"])
        self.assertEqual(query.args[0][:4], ["sudo", "-n", "-E", "env"])
        self.assertEqual(query.kwargs["timeout"], 10)

    def test_failed_sudo_authentication_does_not_start_a_query(self):
        for error in (subprocess.CalledProcessError(1, ["sudo", "-v"]), FileNotFoundError("sudo")):
            with self.subTest(error=error), patch.dict(os.environ, {"SUDO": "1"}, clear=True), \
                 patch.object(build.subprocess, "run", side_effect=error) as execute:
                with self.assertRaisesRegex(SystemExit, "Cannot authenticate sudo"):
                    build.qemu_audio_drivers()
                execute.assert_called_once_with(["sudo", "-v"], cwd=build.ROOT, check=True)

    def test_rejected_pa_falls_back_to_sdl_and_propagates_its_environment(self):
        environment = {"SUDO": "0", "PULSE_SERVER": "unix:/test/server"}
        with patch.dict(os.environ, environment, clear=True), \
             patch.object(Path, "is_socket", return_value=False), \
             patch.object(build, "qemu_audio_drivers", return_value={"pa", "sdl"}), \
             patch.object(build, "probe_qemu_audio", side_effect=["connection refused", None]) as probe, \
             contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            command = shlex.split(build.qemu_cmd())
        self.assertEqual([call.args[0] for call in probe.call_args_list],
                         ["pa,server=unix:/test/server", build.SDL_AUDIO_BACKEND])
        self.assertEqual(command[:4], ["env", "SDL_AUDIODRIVER=pulseaudio", "PULSE_SERVER=unix:/test/server",
                                      "qemu-system-x86_64"])
        self.assertEqual(command[command.index("-audiodev") + 1], build.SDL_AUDIO_BACKEND + ",id=snd0")

    def test_all_failed_outputs_abort_instead_of_selecting_none(self):
        with patch.dict(os.environ, {}, clear=True), \
             patch.object(build, "qemu_audio_drivers", return_value={"pa", "none", "wav"}), \
             patch.object(build, "qemu_audio_candidates", return_value=[("pa", {})]), \
             patch.object(build, "probe_qemu_audio", return_value="connection refused"), \
             contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaisesRegex(SystemExit, "No working QEMU audio output"):
                build.auto_qemu_audio()

    def test_explicit_backend_skips_discovery_including_headless_none(self):
        for backend in ("pa,server=unix:/test/server", "sdl,out.buffer-count=4", "none", "wav,path=/tmp/audio.wav"):
            with self.subTest(backend=backend), \
                 patch.dict(os.environ, {"AUDIO_BACKEND": backend, "SUDO": "0"}, clear=True), \
                 patch.object(build, "auto_qemu_audio") as automatic:
                command = shlex.split(build.qemu_cmd())
                self.assertEqual(command[command.index("-audiodev") + 1], backend + ",id=snd0")
                automatic.assert_not_called()

    def test_command_argument_can_select_a_regression_backend_without_host_audio(self):
        with patch.dict(os.environ, {"AUDIO_BACKEND": "auto", "SUDO": "0"}, clear=True), \
             patch.object(build, "auto_qemu_audio") as automatic:
            command = shlex.split(build.qemu_cmd(audio_backend="wav"))
        self.assertEqual(command[command.index("-audiodev") + 1], "wav,id=snd0")
        automatic.assert_not_called()

    def test_sudo_forwards_audio_and_graphics_settings_with_shell_quoting(self):
        environment = {"SUDO": "1", "AUDIO_BACKEND": "pa", "PULSE_SERVER": "unix:/tmp/sound socket;$(unused)",
                       "XDG_RUNTIME_DIR": "/tmp/session dir", "DISPLAY": ":0", "XAUTHORITY": "/tmp/auth file"}
        with patch.dict(os.environ, environment, clear=True):
            command = shlex.split(build.qemu_cmd())
        self.assertEqual(command[:3], ["sudo", "-E", "env"])
        for name in ("PULSE_SERVER", "XDG_RUNTIME_DIR", "DISPLAY", "XAUTHORITY"):
            self.assertIn(name + "=" + environment[name], command)
        with patch.dict(os.environ, environment, clear=True):
            prefix = build.qemu_prefix({"SDL_AUDIODRIVER": "pulseaudio"})
        self.assertIn("SDL_AUDIODRIVER=pulseaudio", prefix)

    def test_detection_failure_preserves_existing_serial_log(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            serial = root / "serial.log"
            serial.write_text("previous diagnostic log")
            with patch.object(build, "ROOT", root), \
                 patch.object(build, "qemu_cmd", side_effect=SystemExit("no host audio")), \
                 patch.object(build, "run") as execute:
                with self.assertRaises(SystemExit):
                    build.run_qemu()
                execute.assert_not_called()
            self.assertEqual(serial.read_text(), "previous diagnostic log")

    def test_launch_uses_selected_arguments_without_a_login_shell(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            serial = root / "serial.log"
            serial.write_text("previous diagnostic log")
            command = ["qemu-system-x86_64", "-audiodev", "pa,server=unix:/tmp/audio socket,id=snd0"]
            with patch.object(build, "ROOT", root), \
                 patch.object(build, "qemu_cmd", return_value=shlex.join(command)), \
                 patch.object(build, "run") as execute:
                build.run_qemu()
                execute.assert_called_once_with(command)
            self.assertFalse(serial.exists())


class AudioProbeTests(unittest.TestCase):
    def setUp(self):
        codec = patch.object(build, "qemu_hda_codec", return_value=build.DEFAULT_HDA_CODEC)
        codec.start()
        self.addCleanup(codec.stop)

    def probe(self, errors="", returncode=0, output=None):
        if output is None:
            output = json.dumps({"return": {"running": False}, "id": "query-status"}) + "\n"
        process = Mock(returncode=returncode)
        process.communicate.return_value = output, errors
        with patch.object(build, "qemu_prefix", return_value=["qemu-test"]), \
             patch.object(build.subprocess, "Popen", return_value=process) as launch:
            reason = build.probe_qemu_audio("pa", {})
        return reason, launch

    def test_probe_has_no_disk_network_input_or_guest_execution(self):
        reason, launch = self.probe()
        self.assertIsNone(reason)
        command = launch.call_args.args[0]
        self.assertNotIn("-drive", command)
        self.assertNotIn("-bios", command)
        self.assertIn("-S", command)
        self.assertEqual(command[command.index("-nic") + 1], "none")
        self.assertIn(build.DEFAULT_HDA_CODEC + ",audiodev=snd0", command)
        self.assertNotIn("hda-duplex,audiodev=snd0", command)
        self.assertFalse(launch.call_args.kwargs.get("start_new_session", False))
        options = launch.call_args.kwargs
        if sys.version_info >= (3, 11):
            self.assertEqual(options["process_group"], 0)
        else:
            self.assertIs(options["preexec_fn"], os.setpgrp)

    def test_timed_sudo_probe_cannot_request_another_password(self):
        process = Mock(returncode=0)
        process.communicate.return_value = json.dumps({"return": {"running": False}, "id": "query-status"}), ""
        with patch.dict(os.environ, {"SUDO": "1"}, clear=True), \
             patch.object(build.subprocess, "Popen", return_value=process) as launch:
            reason = build.probe_qemu_audio("pa", {})
        self.assertIsNone(reason)
        self.assertEqual(launch.call_args.args[0][:4], ["sudo", "-n", "-E", "env"])

    def test_successful_exit_with_audio_errors_is_rejected(self):
        for errors in ("sdl: SDL_OpenAudioDevice for playback failed\n",
                       "audio: Could not create a backend for voice `dac'\n",
                       "audio: warning: Using timer based audio emulation\n",
                       "ALSA lib confmisc.c: cannot find card '0'\n",
                       "pulseaudio: pa_stream_connect_playback() failed\n"):
            with self.subTest(errors=errors):
                reason, _ = self.probe(errors)
                self.assertIsNotNone(reason)

    def test_nonfatal_cookie_warning_does_not_hide_success(self):
        reason, _ = self.probe("Failed to load cookie file from cookie: Permission denied\n")
        self.assertIsNone(reason)

    def test_nonzero_exit_and_missing_qmp_confirmation_are_rejected(self):
        reason, _ = self.probe("could not connect to PulseAudio server", returncode=1)
        self.assertIn("could not connect", reason)
        reason, _ = self.probe(output="")
        self.assertIn("did not confirm", reason)

    def test_timeout_terminates_probe_process_group(self):
        process = Mock(pid=12345)
        process.communicate.side_effect = [subprocess.TimeoutExpired("qemu-test", 5), ("", "")]
        with patch.object(build, "qemu_prefix", return_value=["qemu-test"]), \
             patch.object(build.subprocess, "Popen", return_value=process), \
             patch.object(build.os, "killpg") as kill:
            reason = build.probe_qemu_audio("pa", {})
        self.assertIn("timed out", reason)
        kill.assert_called_once_with(12345, signal.SIGTERM)

    def test_interrupt_also_cleans_up_probe(self):
        process = Mock()
        process.communicate.side_effect = KeyboardInterrupt
        with patch.object(build, "qemu_prefix", return_value=["qemu-test"]), \
             patch.object(build.subprocess, "Popen", return_value=process), \
             patch.object(build, "stop_audio_probe") as stop:
            with self.assertRaises(KeyboardInterrupt):
                build.probe_qemu_audio("pa", {})
        stop.assert_called_once_with(process)


if __name__ == "__main__":
    unittest.main()
