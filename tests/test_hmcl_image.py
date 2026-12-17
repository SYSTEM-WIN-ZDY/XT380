# SPDX-License-Identifier: Apache-2.0
"""Exercise the two application boundaries without running a downloaded JAR."""
import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from tools import hmcl_image, qemu_sdl


PROFILE = hmcl_image.PROFILE
JVM = "/usr/lib/jvm/jdk-17/bin/java"


class HmclTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.home = self.root / "home with $spaces"
        self.client = self.root / "client"
        self.client.mkdir()
        for name in ("assets", "libraries"):
            (self.client / name).mkdir()
        for name in ("client.jar", "version.json"):
            (self.client / name).touch()
        self.env = dict(HOME=str(self.home), DISPLAY=":55", WAYLAND_DISPLAY="wayland-0", PATH=os.defpath)
        self.workspace = self.home / ".local/share/xj380-hmcl"

    def run_script(self, script, *args, check=True):
        # Keep variable expansion and argument boundaries in Bash, including the real final "$@".
        source = (PROFILE / script).read_text()
        source = source.replace("busybox=/apps/busybox/busybox", "busybox=env")
        source = source.replace("launcher=/usr/share/hmcl", "launcher=" + shlex.quote(str(PROFILE)))
        source = source.replace("client=/usr/share/minecraft-client/1.20.4", "client=" + shlex.quote(str(self.client)))
        source = source.replace("exec /usr/bin/java17", "capture_java")
        capture = r'''
capture_java() {
    printf '%s\0' "$PWD" "${DISPLAY-}" "${WAYLAND_DISPLAY-}" "${GDK_BACKEND-}" \
        "${EGL_PLATFORM-}" "${ALSOFT_DRIVERS-}" "${LD_PRELOAD-}" "$@"
}
'''
        result = subprocess.run(["bash", "-c", capture + source, script, *args], check=check,
                                capture_output=True, text=True, env=self.env)
        if not check:
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(result.stdout, "")
        return result.stdout.split("\0")[:-1]

    def test_first_launch_is_private_and_relaunch_preserves_user_files(self):
        run = self.run_script("hmcl")
        self.assertEqual(run[:4], [str(self.workspace), ":55", "wayland-0", "x11"])
        self.assertIn("-Duser.home=" + str(self.home), run)
        self.assertEqual(run[-2:], ["-jar", str(PROFILE / "HMCL.jar")])
        game = self.workspace / ".minecraft"
        instance = game / "versions/1.20.4"
        self.assertEqual(game.stat().st_mode & 0o777, 0o700)
        self.assertEqual((game / "assets").resolve(), self.client / "assets")
        self.assertEqual((instance / "1.20.4.json").resolve(), self.client / "version.json")
        self.assertFalse((self.workspace / ".hmcl").exists())
        settings = instance / ".hmcl/config/instance-game-settings.json"
        config = json.loads(settings.read_text())
        self.assertEqual(config["commandWrapper"], "/usr/bin/hmcl-minecraft")
        self.assertEqual(config["customJavaPath"], JVM)
        self.assertEqual(set(config["overrideProperties"]), set(config) - {"$schema", "overrideProperties"})
        settings.write_text('{"maxMemory": 1700}')
        (game / "options.txt").write_text("renderDistance:9\n")
        (game / "libraries").unlink()
        (game / "libraries").mkdir()
        self.run_script("hmcl")
        self.assertEqual(settings.read_text(), '{"maxMemory": 1700}')
        self.assertEqual((game / "options.txt").read_text(), "renderDistance:9\n")
        self.assertFalse((game / "libraries").is_symlink())

    def test_missing_session_or_invalid_home_never_seeds_a_workspace(self):
        for name, value in [("DISPLAY", ""), ("WAYLAND_DISPLAY", ""), ("HOME", "relative")]:
            with self.subTest(name=name):
                original = self.env[name]
                self.env[name] = value
                self.run_script("hmcl", check=False)
                self.env[name] = original
                self.assertFalse(self.workspace.exists())

    def test_only_game_drops_x11_and_receives_hmcl_arguments_unchanged(self):
        self.env.update(GDK_BACKEND="x11", XAUTHORITY="/private/session")
        args = ["-Xmx2048m", "-cp", "dir with spaces/lib.jar", "main", "--username", "player", "", "*"]
        run = self.run_script("hmcl-minecraft", JVM, *args)
        self.assertEqual(run[1:6], ["", "wayland-0", "", "wayland", "oss"])
        self.assertTrue(run[6].endswith("/xj380-audio/libxj380_oss.so"))
        self.assertEqual(run[-len(args):], args)
        self.run_script("hmcl-minecraft", "/other/java", check=False)

    def test_terrain_profile_is_optional_and_does_not_change_hmcl_or_users(self):
        original = (PROFILE / "hmcl-minecraft").read_bytes()
        self.assertNotIn(b"-javaagent:", original)
        game = self.root / "usr/bin/hmcl-minecraft"
        game.parent.mkdir(parents=True)
        game.write_bytes(original)
        seed = self.root / "usr/share/hmcl/options.txt"
        seed.parent.mkdir(parents=True)
        seed.write_bytes((PROFILE / "options.txt").read_bytes())
        with patch.object(hmcl_image, "build_terrain_agent", return_value=b"jar") as compile_agent:
            hmcl_image.stage_terrain(self.root, self.root / "jdk")
        compile_agent.assert_called_once_with(self.root / "jdk",
                                              self.root / "usr/share/minecraft-client/1.20.4/libraries")
        self.assertEqual((self.root / hmcl_image.TERRAIN_JAR).read_bytes(), b"jar")
        wrapper = game.read_bytes()
        self.assertIn(b"-javaagent:/usr/share/hmcl/terrain.jar", wrapper)
        self.assertIn(b"-XX:+UseCompressedOops", wrapper)
        self.assertEqual(wrapper.split(b'"-Duser.home=')[-1], original.split(b'"-Duser.home=')[-1])
        self.assertEqual(seed.read_bytes(), (PROFILE / "options.txt").read_bytes().replace(
            b"renderDistance:6", b"renderDistance:12").rstrip() + b"\nmaxFps:260\n")
        self.assertFalse(self.home.exists())
        with self.assertRaises(ValueError):
            hmcl_image.terrain_launcher(wrapper)
        with self.assertRaises(ValueError):
            hmcl_image.terrain_launcher(b"exec java")

    def test_high_fps_only_changes_the_new_player_distance_and_cap(self):
        with self.assertRaisesRegex(ValueError, "requires --terrain-jdk"):
            hmcl_image.build(self.root / "unbuilt.img", {}, {}, high_fps=True)
        self.assertFalse((self.root / "unbuilt.img").exists())
        seed = self.root / "usr/share/hmcl/options.txt"
        with patch.object(hmcl_image, "build_terrain_agent", return_value=b"jar"):
            hmcl_image.stage_terrain(self.root, self.root / "jdk", high_fps=True)
        self.assertEqual(seed.read_bytes(), (PROFILE / "options.txt").read_bytes().replace(
            b"renderDistance:6", b"renderDistance:2").rstrip() + b"\nmaxFps:260\n")
        self.assertFalse(self.home.exists())

    def test_image_build_never_replaces_an_existing_disk(self):
        disk = self.root / "save.img"
        disk.write_bytes(b"existing world")
        with self.assertRaises(FileExistsError):
            hmcl_image.build(disk, {}, {})
        self.assertEqual(disk.read_bytes(), b"existing world")

    def test_local_only_lock_and_verified_snapshot(self):
        lock = hmcl_image.load_lock()
        path = self.root / "bad.json"
        for broken in (dict(lock, release_image_inclusion=True), dict(lock, packages=lock["packages"][1:])):
            path.write_text(json.dumps(broken))
            with self.assertRaises(ValueError):
                hmcl_image.load_lock(path)
        (self.root / lock["packages"][0]["archive"]).write_bytes(b"changed")
        with patch.object(hmcl_image, "CACHE", self.root), self.assertRaisesRegex(ValueError, "damaged"):
            hmcl_image.copy_inputs(lock, self.root / "snapshot")

    def test_gtk_merge_preserves_existing_libraries(self):
        hmcl_image.install_library(self.root, "libtest.so", b"base")
        with self.assertRaises(ValueError):
            hmcl_image.install_library(self.root, "libtest.so", b"overlay")
        self.assertEqual((self.root / "usr/lib/libtest.so").read_bytes(), b"base")

    def test_offline_boot_uses_probed_hda_and_escapes_image_name(self):
        with patch.object(hmcl_image.ninja_build, "qemu_hda_codec", return_value="hda-output"):
            cmd = hmcl_image.qemu_command(self.root / "a,b.img", "none")
        self.assertIn("hda-output,audiodev=snd0", cmd)
        self.assertIn("virtio-vga-gl", cmd)
        self.assertEqual(cmd[cmd.index("-smp") + 1], "6")
        self.assertEqual(cmd[cmd.index("-m") + 1], "6144")
        self.assertEqual(cmd[cmd.index("-nic") + 1], "none")
        self.assertIn("a,,b.img", cmd[cmd.index("-drive") + 1])

    def test_resource_overrides_leave_other_guest_settings_unchanged(self):
        image = self.root / "test.img"
        with patch.object(hmcl_image.ninja_build, "qemu_hda_codec", return_value="hda-output"):
            expected = hmcl_image.qemu_command(image, "none")
            expected[expected.index("-smp") + 1] = "4"
            expected[expected.index("-m") + 1] = "4608"
            self.assertEqual(hmcl_image.qemu_command(image, "none", cpus=4, memory_mib=4608), expected)
            for cpus, memory in ((0, 6144), (6, -1)):
                with self.assertRaises(ValueError):
                    hmcl_image.qemu_command(image, "none", cpus=cpus, memory_mib=memory)

    def test_normal_run_keeps_one_graphical_console_and_combines_audio_with_wslg(self):
        image = self.root / "test.img"
        image.touch()
        settings = {"DISPLAY": ":0", "MESA_D3D12_DEFAULT_ADAPTER_NAME": "NVIDIA"}
        with patch.dict(os.environ, settings, clear=True), patch.object(Path, "exists", return_value=True), \
                patch.object(hmcl_image.ninja_build, "auto_qemu_audio", return_value=("pa", {"PULSE_SERVER": "test"})), \
                patch.object(hmcl_image.ninja_build, "qemu_hda_codec", return_value="hda-output"), \
                patch.object(hmcl_image.subprocess, "run") as run:
            hmcl_image.run(image)
        cmd = run.call_args.args[0]
        for flag in ("-serial", "-monitor"):
            self.assertEqual(cmd.count(flag), 1)
            self.assertEqual(cmd[cmd.index(flag) + 1], "none")
        self.assertEqual(cmd[cmd.index("-display") + 1], "sdl,gl=core,show-cursor=on")
        env = run.call_args.kwargs["env"]
        self.assertEqual(env["GALLIUM_DRIVER"], "d3d12")
        self.assertEqual(env["SDL_VIDEODRIVER"], "x11")
        self.assertEqual(env["SDL_VIDEO_X11_FORCE_EGL"], "0")
        self.assertEqual(env["SDL_MOUSE_RELATIVE_MODE_WARP"], "0")
        self.assertEqual(env["MESA_D3D12_DEFAULT_ADAPTER_NAME"], "NVIDIA")
        self.assertEqual(env["PULSE_SERVER"], "test")

    def test_fast_virgl_exposes_only_the_verified_module_during_the_child_lifetime(self):
        image = self.root / "test.img"
        image.touch()
        module = self.root / hmcl_image.FAST_VIRGL.name
        module.write_bytes(b"private test module")
        qemu = self.root / "qemu"
        qemu.write_bytes(b"test executable")
        inherited = {"QEMU_MODULE_DIR": "other", "LD_PRELOAD": "other.so", "AUDIO_BACKEND": "none"}
        directories = []

        def check_child(command, *, env, check):
            self.assertTrue(check)
            self.assertEqual(command[0], str(qemu.resolve()))
            self.assertNotIn("LD_PRELOAD", env)
            private = Path(env["QEMU_MODULE_DIR"])
            directories.append(private)
            self.assertEqual(list(private.iterdir()), [private / module.name])
            self.assertEqual((private / module.name).read_bytes(), module.read_bytes())

        with patch.dict(os.environ, inherited, clear=True), patch.object(hmcl_image, "FAST_VIRGL", module), \
                patch.object(hmcl_image, "FAST_VIRGL_SHA256", hashlib.sha256(module.read_bytes()).hexdigest()), \
                patch.object(hmcl_image, "FAST_QEMU_SHA256", hashlib.sha256(qemu.read_bytes()).hexdigest()), \
                patch.object(hmcl_image.shutil, "which", return_value=str(qemu)), \
                patch.object(hmcl_image.ninja_build, "qemu_hda_codec", return_value="hda-output"), \
                patch.object(hmcl_image.subprocess, "run", side_effect=check_child) as run:
            hmcl_image.run(image, fast_virgl=True)
            self.assertFalse(directories[0].exists())
            for name, value in inherited.items():
                self.assertEqual(os.environ[name], value)
            module.write_bytes(b"other")
            with self.assertRaisesRegex(ValueError, "VirGL module"):
                hmcl_image.run(image, fast_virgl=True)
            qemu.write_bytes(b"different build")
            with self.assertRaisesRegex(ValueError, "QEMU"):
                hmcl_image.run(image, fast_virgl=True)
            run.assert_called_once()

    def test_wslg_gpu_load_warning_is_advisory_and_requires_an_unambiguous_adapter(self):
        env = {"GALLIUM_DRIVER": "d3d12", "MESA_D3D12_DEFAULT_ADAPTER_NAME": "NVIDIA"}
        with patch.object(hmcl_image.shutil, "which", return_value="/bin/nvidia-smi"), \
                patch.object(hmcl_image.subprocess, "check_output") as query, patch("builtins.print") as emit:
            hmcl_image.warn_if_gpu_busy(dict(env, MESA_D3D12_DEFAULT_ADAPTER_NAME="Intel"))
            hmcl_image.warn_if_gpu_busy(dict(env, GALLIUM_DRIVER="llvmpipe"))
            query.assert_not_called()
            for output in ("14, 2100, 8192", "N/A, 7800, 8192", "92, 0, 0", "92, 7000, 8192\n2, 1200, 8192"):
                query.return_value = output
                hmcl_image.warn_if_gpu_busy(env)
            query.side_effect = subprocess.TimeoutExpired("nvidia-smi", 1)
            hmcl_image.warn_if_gpu_busy(env)
            emit.assert_not_called()
            query.side_effect = None
            query.return_value = "94, 7595, 8192\n"
            hmcl_image.warn_if_gpu_busy(env)
            emit.assert_called_once()
            self.assertIn("94%", emit.call_args.args[0])

    def test_wslg_prefers_available_nvidia_for_d3d12_unless_overridden(self):
        adapter = "MESA_D3D12_DEFAULT_ADAPTER_NAME"
        for dxg, nvidia, overrides, expected in (
            (True, True, {}, "NVIDIA"),
            (True, False, {}, None),
            (False, True, {}, None),
            (True, True, {adapter: "Intel"}, "Intel"),
            (True, True, {"GALLIUM_DRIVER": "llvmpipe"}, None),
            (True, True, {"LIBGL_ALWAYS_SOFTWARE": "1"}, None),
            (True, True, {"MESA_LOADER_DRIVER_OVERRIDE": "zink"}, None),
        ):
            settings = {"DISPLAY": ":0", **overrides}
            with self.subTest(dxg=dxg, nvidia=nvidia, overrides=overrides), \
                    patch.dict(os.environ, settings, clear=True), \
                    patch.object(qemu_sdl, "WSL_GPU") as gpu, patch.object(qemu_sdl, "WSL_NVIDIA") as driver:
                gpu.exists.return_value = dxg
                driver.is_file.return_value = nvidia
                self.assertEqual(hmcl_image.display_environment().get(adapter), expected)
                self.assertEqual(dict(os.environ), settings)

    def test_wslg_uses_window_motion_even_when_wayland_is_explicit(self):
        settings = {"SDL_VIDEODRIVER": "wayland", "SDL_MOUSE_RELATIVE_MODE_WARP": "0"}
        for dxg, expected in ((True, "sdl,gl=core,show-cursor=on"), (False, "sdl,gl=core")):
            with self.subTest(dxg=dxg), patch.dict(os.environ, settings, clear=True), \
                    patch.object(Path, "exists", return_value=dxg), \
                    patch.object(hmcl_image.ninja_build, "qemu_hda_codec", return_value="hda-output"):
                cmd = hmcl_image.qemu_command(self.root / "test.img", "none")
                self.assertEqual(cmd[cmd.index("-display") + 1], expected)
                self.assertEqual(hmcl_image.display_environment()["SDL_VIDEODRIVER"], "wayland")

    def test_display_defaults_respect_other_hosts_and_explicit_driver_choices(self):
        for dxg, settings in (
            (False, {"DISPLAY": ":1"}),
            (True, {"WAYLAND_DISPLAY": "wayland-0"}),
            (True, {"DISPLAY": ":0", "LIBGL_ALWAYS_SOFTWARE": "true"}),
            (True, {"DISPLAY": ":0", "MESA_LOADER_DRIVER_OVERRIDE": "zink"}),
            (True, {"DISPLAY": ":0", "SDL_VIDEODRIVER": "wayland", "GALLIUM_DRIVER": "llvmpipe"}),
        ):
            with self.subTest(settings=settings), patch.dict(os.environ, settings, clear=True), \
                    patch.object(Path, "exists", return_value=dxg):
                env = hmcl_image.display_environment()
                self.assertEqual(env.get("GALLIUM_DRIVER"), settings.get("GALLIUM_DRIVER"))
                self.assertEqual(dict(os.environ), settings)
                if "SDL_VIDEODRIVER" in settings or "DISPLAY" not in settings:
                    self.assertEqual(env.get("SDL_VIDEODRIVER"), settings.get("SDL_VIDEODRIVER"))

    def test_wslg_prefers_glx_without_warp_and_respects_overrides(self):
        hint = "SDL_MOUSE_RELATIVE_MODE_WARP"
        egl = "SDL_VIDEO_X11_FORCE_EGL"
        display = self.root / "wayland-0"
        session = {"DISPLAY": ":0", "XDG_RUNTIME_DIR": str(self.root), "WAYLAND_DISPLAY": display.name}
        wayland_only = {"XDG_RUNTIME_DIR": str(self.root), "WAYLAND_DISPLAY": display.name}
        for dxg, settings, driver, force_egl, warp in (
            (True, session, "x11", "0", "0"),
            (True, wayland_only, "wayland", None, "0"),
            (True, {"WAYLAND_DISPLAY": str(display)}, "wayland", None, "0"),
            (True, dict(wayland_only, WAYLAND_DISPLAY="missing"), None, None, None),
            (True, dict(session, SDL_VIDEODRIVER="wayland"), "wayland", None, "0"),
            (True, dict(session, SDL_VIDEO_X11_FORCE_EGL="1"), "x11", "1", "0"),
            (True, dict(session, SDL_MOUSE_RELATIVE_MODE_WARP="1"), "x11", "0", "1"),
            (True, {"WAYLAND_DISPLAY": "wayland-0"}, None, None, None),
            (False, session, "x11", None, None),
        ):
            with self.subTest(settings=settings), patch.dict(os.environ, settings, clear=True), \
                    patch.object(Path, "exists", return_value=dxg), \
                    patch.object(Path, "is_socket", lambda path: path == display):
                env = hmcl_image.display_environment()
                self.assertEqual(env.get("SDL_VIDEODRIVER"), driver)
                self.assertEqual(env.get(egl), force_egl)
                self.assertEqual(env.get(hint), warp)
                self.assertEqual(dict(os.environ), settings)


if __name__ == "__main__":
    unittest.main()
