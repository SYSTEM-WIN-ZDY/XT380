# SPDX-License-Identifier: Apache-2.0
"""Exercise both actual installer packagers and their explicit filesystem profile."""
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]


def load_build(base):
    spec = importlib.util.spec_from_file_location("installer_build_" + base.name, base / "tools/ninja_build.py")
    build = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(build)
    return build


def pak2_records(data):
    """Read only wire fields needed to independently check packaged identity."""
    assert data[:8] == b"XJPAK20\0"
    records, offset = {}, 64
    for _ in range(struct.unpack_from("<Q", data, 24)[0]):
        fields = struct.unpack_from("<QIHHQQIIIIqII", data, offset)
        size, path_size, kind, attributes, identity, payload_size, mode, uid, gid, nsec, sec, attr_size, _ = fields
        path = data[offset + 64:offset + 64 + path_size]
        payload = data[offset + 64 + path_size:offset + 64 + path_size + payload_size]
        attrs = data[offset + size - attr_size:offset + size] if attr_size else b""
        records[path] = (kind, attributes, identity, payload, mode, uid, gid, sec, nsec, attrs)
        offset += size
    assert offset == len(data)
    return records


class InstallerBuildProfileTests(unittest.TestCase):
    bases = (ROOT, ROOT / "OpenXJ380")

    def test_system_profile_passes_staging_before_actual_package_encoder(self):
        for base in self.bases:
            build = load_build(base)
            for profile in (None, "ext4"):
                with self.subTest(base=base.name, profile=profile), \
                     tempfile.TemporaryDirectory(prefix="xj380-installer-profile-") as temporary:
                    work = Path(temporary)
                    root, output = work / "stage", work / "system.pak"
                    calls = []
                    attribute_supported = []

                    def stage(destination, *, include_linux_compat, filesystem):
                        self.assertTrue(include_linux_compat)
                        self.assertEqual(destination, root)
                        calls.append(("stage", filesystem))
                        destination.mkdir()
                        file = destination / "file"
                        file.write_bytes(b"package fixture\0\xff")
                        file.chmod(0o640)
                        os.utime(file, ns=(1730000000123456789, 1730000000123456789))
                        os.link(file, destination / "hardlink")
                        (destination / "symlink").symlink_to("file")
                        (destination / "dangling").symlink_to("missing")
                        try:
                            os.setxattr(file, "user.installer-profile", b"opaque\0\xff")
                            attribute_supported.append(True)
                        except OSError:
                            attribute_supported.append(False)

                    execute = build.run

                    def pack_or_execute(arguments, **kwargs):
                        if arguments[:2] == ["python3", "tools/make_pak.py"]:
                            calls.append(("pack", arguments[2:]))
                            # Use the selected checkout's actual standalone encoder.
                            subprocess.run([sys.executable, str(base / "tools/make_pak.py"), *arguments[2:]],
                                           check=True, capture_output=True)
                        else:
                            execute(arguments, **kwargs)

                    environment = {"INSTALLER_SYSTEM_ROOT": str(root), "INSTALLER_SYSTEM_PAK": str(output),
                                   "INSTALLER_BOOT_ROOT": str(work / "boot"),
                                   "MAKE_PAK": "tools/make_pak.py", "VDISK_FS": "ext4"}
                    with mock.patch.dict(os.environ, environment), \
                         mock.patch.object(build, "installer_prepare") as prepare, \
                         mock.patch.object(build, "load_wine_runtime", create=True) as runtime, \
                         mock.patch.object(build, "stage_full_system", side_effect=stage), \
                         mock.patch.object(build, "run", side_effect=pack_or_execute):
                        os.environ.pop("INSTALLER_FS", None)
                        runtime.return_value.stage_desktop.side_effect = lambda path: (path / "wine-fixture").touch()
                        build.installer_system_stage(filesystem=profile)
                    prepare.assert_called_once_with()
                    expected = profile or "ext4"
                    self.assertEqual(calls[0], ("stage", expected))
                    arguments = [str(root), str(output)]
                    if expected == "ext4":
                        arguments += ["--format", "pak2"]
                        records = pak2_records(output.read_bytes())
                        if base == ROOT:
                            runtime.return_value.fetch.assert_called_once_with()
                            runtime.return_value.stage_desktop.assert_called_once_with(root)
                            self.assertIn(b"/wine-fixture", records)
                        else:
                            self.assertNotIn(b"/wine-fixture", records)
                        self.assertEqual(records[b"/symlink"][0], 3)
                        self.assertEqual(records[b"/symlink"][3], b"file")
                        self.assertEqual(records[b"/dangling"][3], b"missing")
                        self.assertEqual(records[b"/hardlink"][0], 4)
                        self.assertEqual(records[b"/hardlink"][2], records[b"/file"][2])
                        self.assertEqual(records[b"/file"][4], 0o640)
                        self.assertEqual(records[b"/file"][7:9], (1730000000, 123456789))
                        if attribute_supported[0]:
                            self.assertEqual(records[b"/file"][1], 1)
                            self.assertIn(b"user.installer-profile", records[b"/file"][9])
                            self.assertIn(b"opaque\0\xff", records[b"/file"][9])
                    self.assertEqual(calls[1], ("pack", arguments))

    def test_environment_profile_and_cli_override_are_explicit(self):
        for base in self.bases:
            build = load_build(base)
            for environment, argument, expected in (("ext4", None, "ext4"), ("fat32", "ext4", "ext4")):
                with self.subTest(base=base.name, environment=environment, argument=argument), \
                     tempfile.TemporaryDirectory(prefix="xj380-installer-override-") as temporary, \
                     mock.patch.dict(os.environ, {"INSTALLER_FS": environment, "INSTALLER_SYSTEM_ROOT": temporary,
                                                 "INSTALLER_BOOT_ROOT": str(Path(temporary) / "boot")}), \
                     mock.patch.object(build, "installer_prepare"), mock.patch.object(build, "reset_dir"), \
                     mock.patch.object(build, "load_wine_runtime", create=True), \
                     mock.patch.object(build, "prepare_fat32_installer_boot", create=True), \
                     mock.patch.object(build, "stage_full_system") as stage, mock.patch.object(build, "run"):
                    build.installer_system_stage(filesystem=argument)
                    self.assertEqual(stage.call_args.kwargs["filesystem"], expected)

            arguments = ["ninja_build.py", "installer-system-stage", "--installer-fs", "ext4"]
            with mock.patch.object(sys, "argv", arguments), \
                 mock.patch.object(build, "installer_system_stage") as stage:
                build.main()
            stage.assert_called_once_with(filesystem="ext4")

    def test_gui_root_keeps_legacy_encoder_when_system_profile_is_ext4(self):
        for base in self.bases:
            build = load_build(base)
            with self.subTest(base=base.name), tempfile.TemporaryDirectory(prefix="xj380-installer-gui-pak1-") as temporary:
                root, output = Path(temporary) / "root", Path(temporary) / "gui.pak"
                with mock.patch.dict(os.environ, {"INSTALLER_FS": "ext4", "VDISK_FS": "ext4",
                                                  "INSTALLER_ROOT": str(root), "INSTALLER_ROOT_PAK": str(output),
                                                  "MAKE_PAK": "tools/make_pak.py"}), \
                     mock.patch.object(build, "cp"), mock.patch.object(build, "copy_common_assets", create=True), \
                     mock.patch.object(build, "copy_app", create=True), \
                     mock.patch.object(build, "copy_system_apps"), mock.patch.object(build, "reset_dir"), \
                     mock.patch.object(build, "stage_full_system") as full, \
                     mock.patch.object(build, "run") as run:
                    build.installer_root_stage()
                run.assert_called_once_with(["python3", "tools/make_pak.py", str(root), str(output)])
                full.assert_not_called()

    def test_malformed_profiles_refused_before_preparation_or_staging(self):
        for base in self.bases:
            build = load_build(base)
            for invalid in ("", "EXT4", "ext3", "fat32", "both", "ext4 --format pak1"):
                with self.subTest(base=base.name, invalid=invalid), \
                     mock.patch.dict(os.environ, {"INSTALLER_FS": invalid}), \
                     mock.patch.object(build, "installer_prepare") as prepare, \
                     mock.patch.object(build, "reset_dir") as reset, \
                     mock.patch.object(build, "stage_full_system") as stage, \
                     mock.patch.object(build, "run") as run:
                    with self.assertRaises(SystemExit):
                        build.installer_system_stage()
                    prepare.assert_not_called()
                    reset.assert_not_called()
                    stage.assert_not_called()
                    run.assert_not_called()

    def test_installer_option_is_rejected_by_unrelated_commands(self):
        for base in self.bases:
            for command in ("vdisk", "complete", "installer-root-stage", "installer-iso"):
                result = subprocess.run([sys.executable, str(base / "tools/ninja_build.py"), command,
                                         "--installer-fs", "ext4"], capture_output=True, text=True)
                self.assertEqual(result.returncode, 2)
                self.assertIn("--installer-fs applies only to installer-system-stage", result.stderr)

    def test_generators_forward_validated_profile_without_running_ninja(self):
        for base in self.bases:
            for profile in (None, "ext4", "fat32", "both", "unsupported"):
                with self.subTest(base=base.name, profile=profile), \
                     tempfile.TemporaryDirectory(prefix="xj380-installer-graph-") as temporary:
                    output = Path(temporary) / "build.ninja"
                    environment = dict(os.environ)
                    environment.pop("INSTALLER_FS", None)
                    if profile is not None:
                        environment["INSTALLER_FS"] = profile
                    result = subprocess.run([sys.executable, str(base / "tools/gen_ninja.py"),
                                             "--out", str(output)], cwd=base, env=environment,
                                            capture_output=True, text=True, timeout=60)
                    if profile in ("fat32", "both", "unsupported"):
                        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                        self.assertFalse(output.exists())
                        continue
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    graph = output.read_text()
                    self.assertIn("installer_fs = " + (profile or "ext4") + "\n", graph)
                    self.assertIn("cmd = installer-system-stage --installer-fs $installer_fs\n", graph)
                    self.assertIn("cmd = installer-root-stage\n", graph)
                    for name in ("malloc", "calloc", "free", "realloc", "aligned_alloc"):
                        self.assertIn("--wrap=" + name, graph)


if __name__ == "__main__":
    unittest.main()
