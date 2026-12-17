# SPDX-License-Identifier: Apache-2.0
"""Host-side checks for the private GTAVC desktop runner. No game or VM required."""
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from tools import run_gtavc as runner


class RunnerTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.work = Path(folder.name)
        self.image = self.work / "vice, city.img"

    def args(self, *options):
        return runner.parser().parse_args(["start", "--work", str(self.work), *options])

    def test_default_isolated_snapshot(self):
        command = runner.command(self.args(), self.image, self.work)
        self.assertIn("kvm", command)
        self.assertIn("sdl,gl=on", command)
        self.assertIn("virtio-vga-gl", command)
        self.assertIn("ich9-intel-hda", command)
        self.assertIn("hda-output,audiodev=sound", command)
        self.assertEqual(command[command.index("-nic") + 1], "none")
        self.assertEqual(command[command.index("-serial") + 1], "file:serial.log")
        self.assertEqual(command[command.index("-parallel") + 1], "none")
        self.assertEqual(command[command.index("-qmp") + 1], "unix:qmp.sock,server=on,wait=off")
        self.assertIn("vice,, city.img,snapshot=on", command[command.index("-drive") + 1])
        self.assertNotIn("XJ380.img", " ".join(command))

    def test_persist_tcg_audio_opt_in(self):
        command = runner.command(self.args("--persist", "--audio", "wav", "--tcg"), self.image, self.work)
        self.assertNotIn("snapshot", command[command.index("-drive") + 1])
        self.assertIn("tcg", command)
        self.assertNotIn("kvm", command)
        self.assertIn(str(self.work / "hda.wav"), command[command.index("-audiodev") + 1])

    @mock.patch.dict(os.environ, {"LIBGL_ALWAYS_SOFTWARE": "1", "GALLIUM_DRIVER": "llvmpipe"})
    def test_explicit_wsl_renderer_and_software_control(self):
        gpu = runner.gl_environment(self.args("--adapter", "NVIDIA", "--offscreen"))
        self.assertEqual(gpu["SDL_VIDEODRIVER"], "offscreen")
        self.assertEqual(gpu["GALLIUM_DRIVER"], "d3d12")
        self.assertNotIn("LIBGL_ALWAYS_SOFTWARE", gpu)
        self.assertEqual(gpu["MESA_D3D12_DEFAULT_ADAPTER_NAME"], "NVIDIA")
        cpu = runner.gl_environment(self.args("--software"))
        self.assertEqual(cpu["GALLIUM_DRIVER"], "llvmpipe")
        self.assertEqual(cpu["LIBGL_ALWAYS_SOFTWARE"], "1")
        self.assertNotIn("MESA_D3D12_DEFAULT_ADAPTER_NAME", cpu)

    @mock.patch.object(subprocess, "run")
    def test_unexpected_renderer_fails(self, run):
        run.return_value = subprocess.CompletedProcess([], 0, stdout="llvmpipe\n")
        with self.assertRaisesRegex(RuntimeError, "unexpected host"):
            runner.checked_renderer(self.args(), {})
        self.assertEqual(runner.checked_renderer(self.args("--software"), {}), "llvmpipe")
        run.return_value = subprocess.CompletedProcess([], 0, stdout="D3D12 (Intel)\n")
        with self.assertRaisesRegex(RuntimeError, "unexpected host"):
            runner.checked_renderer(self.args("--adapter", "NVIDIA"), {})

    def test_refuse_repository_or_missing_image(self):
        for candidate in (ROOT / "XJ380.img", Path("relative.img"), self.image):
            with self.subTest(candidate=candidate), mock.patch.dict(os.environ, {"GTAVC_IMAGE": str(candidate)}), \
                    mock.patch.object(subprocess, "Popen") as spawn:
                with self.assertRaises(ValueError):
                    runner.start(self.args(), self.work)
                spawn.assert_not_called()

    @mock.patch.object(runner.socket, "socket")
    def test_qmp_events_do_not_mask_errors(self, make_socket):
        stream = io.BytesIO(b'{"QMP":{}}\n{"return":{}}\n{"event":"RESUME"}\n{"return":{"running":true}}\n'
                            b'{"error":{"desc":"bad key"}}\n')
        make_socket.return_value.makefile.return_value = stream
        with runner.QMP(self.work) as qmp:
            self.assertTrue(qmp.call("query-status")["running"])
            with self.assertRaisesRegex(RuntimeError, "bad key"):
                qmp.key("wrong")
        make_socket.return_value.close.assert_called_once()
        self.assertEqual(json.loads(make_socket.return_value.sendall.call_args_list[0].args[0])["execute"],
                         "qmp_capabilities")

    @mock.patch.object(runner.socket, "socket")
    def test_capture_cannot_escape_or_replace(self, make_socket):
        make_socket.return_value.makefile.return_value = io.BytesIO(b'{"QMP":{}}\n{"return":{}}\n')
        (self.work / "saved.png").touch()
        (self.work / "link.png").symlink_to("missing")
        with runner.QMP(self.work) as qmp:
            for label in ("../escape", "saved", "link", "/tmp/other", ""):
                with self.assertRaises(ValueError):
                    qmp.screenshot(label)
        self.assertEqual(make_socket.return_value.sendall.call_count, 1)

    @mock.patch.object(runner.socket, "socket")
    def test_offscreen_requests_only_one_capture(self, make_socket):
        make_socket.return_value.makefile.return_value = io.BytesIO(b'{"QMP":{}}\n{"return":{}}\n')
        (self.work / "capture.so").touch()
        request, frame = self.work / "capture.request", self.work / "capture.ppm"

        def swap(_delay):
            self.assertTrue(request.is_file())
            request.unlink()
            frame.write_bytes(b"P6\n2 1\n255\n" + bytes((0, 255, 0, 0, 0, 255)))

        with runner.QMP(self.work) as qmp, mock.patch.object(runner.time, "sleep", side_effect=swap) as sleep:
            qmp.screenshot("colors")
            sleep.assert_called_once()
        self.assertEqual(make_socket.return_value.sendall.call_count, 1)
        self.assertFalse(request.exists())
        self.assertFalse(frame.exists())
        self.assertEqual((self.work / "colors.png").read_bytes()[:8], b"\x89PNG\r\n\x1a\n")

    @mock.patch.object(runner.socket, "socket")
    def test_window_capture_follows_qmp_peer(self, make_socket):
        make_socket.return_value.makefile.return_value = io.BytesIO(b'{"QMP":{}}\n{"return":{}}\n')
        make_socket.return_value.getsockopt.return_value = struct.pack("3i", 9876, 1000, 1000)
        window = mock.Mock()
        window.capture_pid.return_value = (1, 1, bytes((1, 2, 3)), 42)
        with runner.QMP(self.work) as qmp, mock.patch.dict(sys.modules, {"x11_window_capture": window}):
            qmp.screenshot("visible")
        window.capture_pid.assert_called_once_with(9876)
        self.assertTrue((self.work / "visible.png").is_file())
        self.assertFalse((self.work / "capture.ppm").exists())

    @mock.patch.object(runner.socket, "socket")
    def test_missing_frame_clears_request(self, make_socket):
        make_socket.return_value.makefile.return_value = io.BytesIO(b'{"QMP":{}}\n{"return":{}}\n')
        (self.work / "capture.so").touch()
        with runner.QMP(self.work) as qmp, mock.patch.object(runner.time, "monotonic", side_effect=(0, 11)):
            with self.assertRaisesRegex(TimeoutError, "no GL frame"):
                qmp.screenshot("stalled")
        self.assertFalse((self.work / "capture.request").exists())
        self.assertFalse((self.work / "stalled.png").exists())

    @mock.patch.object(runner.time, "sleep")
    @mock.patch.object(runner, "await_serial")
    @mock.patch.object(runner, "QMP")
    def test_oobe_and_run_use_normal_input(self, client, wait, sleep):
        (self.work / "serial.log").write_text("XJ380 Boot Manager")
        qmp = client.return_value.__enter__.return_value
        runner.automate(self.args("--auto"), self.work)
        account = self.work / "credentials.json"
        self.assertEqual(account.stat().st_mode & 0o777, 0o600)
        saved = json.loads(account.read_text())
        self.assertEqual(qmp.text.call_args_list, [mock.call(saved["username"]), mock.call(saved["password"]),
                                                  mock.call(saved["password"]), mock.call("/apps/gtavc.desktop")])
        qmp.key.assert_any_call("meta_l-r")
        qmp.key.assert_any_call("shift")
        qmp.key.assert_any_call("ctrl-a")
        qmp.click.assert_not_called()
        qmp.reset_mock()
        runner.automate(self.args("--auto", "--credentials", str(account)), self.work)
        self.assertEqual(qmp.text.call_args_list, [mock.call(saved["password"]), mock.call("/apps/gtavc.desktop")])
        self.assertNotIn(mock.call("shift"), qmp.key.call_args_list)


if __name__ == "__main__":
    unittest.main()
