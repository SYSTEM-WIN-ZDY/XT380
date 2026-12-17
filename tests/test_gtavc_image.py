# SPDX-License-Identifier: Apache-2.0
"""Exercise private image staging with synthetic assets and no VM or disk tools."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import ANY, Mock, patch

import tools
from tools import gtavc_image as profile
from tools import ninja_build


class GtavcImageTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="gtavc tests ")
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name)
        self.source = self.base / "Vice City"
        self.image = self.base / "Private Images/Vice City.img"
        self.stage = self.base / "temporary"
        self.stage.mkdir()
        for name in profile.REQUIRED:
            self.add_asset(name.replace("audio/", "Audio/").replace("text/", "TEXT/"))

        environment = patch.dict(os.environ, {"GTAVC_ROOT": str(self.source), "GTAVC_IMAGE": str(self.image)})
        environment.start()
        self.addCleanup(environment.stop)
        staging = patch.object(profile, "STAGE_PARENT", self.stage)
        staging.start()
        self.addCleanup(staging.stop)

    def add_asset(self, name, data=b"fixture"):
        path = self.source / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def test_explicit_external_paths(self):
        self.assertEqual(profile.image_paths(), (self.source, self.image))
        for key in ("GTAVC_ROOT", "GTAVC_IMAGE"):
            for value in ("", "relative", str(self.base / "other/../bad.img")):
                with self.subTest(key=key, value=value), patch.dict(os.environ, {key: value}):
                    with self.assertRaisesRegex(ValueError, key):
                        profile.image_paths()
        for path in (self.source, self.source / "models/gta3.img", self.source / "new/image.img"):
            with self.subTest(path=path), patch.dict(os.environ, GTAVC_IMAGE=str(path)):
                with self.assertRaisesRegex(ValueError, "overlap"):
                    profile.image_paths()

    def test_rejects_main_checkout_linked_checkout_and_aliases(self):
        for name in ("main", "linked"):
            repo = self.base / name
            repo.mkdir()
            if name == "main":
                (repo / ".git").mkdir()
                (repo / ".git/HEAD").write_text("ref: refs/heads/main")
            else:
                (repo / ".git").write_text("gitdir: elsewhere")
            for key in ("GTAVC_ROOT", "GTAVC_IMAGE"):
                with self.subTest(name=name, key=key), patch.dict(os.environ, {key: str(repo / "out/test.img")}):
                    with self.assertRaisesRegex(ValueError, "Git"):
                        profile.image_paths()
            with patch.object(profile, "STAGE_PARENT", repo):
                with self.assertRaisesRegex(ValueError, "Git"):
                    profile.image_paths()

        alias = self.base / "alias"
        alias.symlink_to(self.source, target_is_directory=True)
        for key, path in (("GTAVC_ROOT", alias), ("GTAVC_IMAGE", alias / "test.img")):
            with self.subTest(key=key), patch.dict(os.environ, {key: str(path)}):
                with self.assertRaisesRegex(ValueError, "symlink"):
                    profile.image_paths()
        self.image.parent.mkdir()
        os.link(self.source / "models/gta3.img", self.image)
        with self.assertRaisesRegex(ValueError, "hard links"):
            profile.image_paths()

    def test_allowlist_normalizes_only_guest_paths(self):
        selected = ("Audio/City.mp3", "data/maps/Beach/MAIN.IPL", "skins/Player.BMP",
                    "models/generic/Air.DFF", "movies/Logo.mpg")
        for name in selected:
            self.add_asset(name)
        for name in ("gta-vc.exe", "Mss32.dll", "Audio/Mss32.dll", "mp3/private.mp3", "Audio/private.mp3", "GTAVCsf1.b",
                     "data/GTAVCsf2.b", "data/User Files/save.dat", "skins/guide.jpg", "models/.secret.txd",
                     "models/TXD.IMG", "models/txd.Dir", "models/extra.img", "anim/extra.dir",
                     "data/CAPS.DAT", "Audio/sound.cache"):
            self.add_asset(name)
        files = profile.asset_plan(self.source)
        self.assertEqual(set(files), profile.REQUIRED | {name.lower() for name in selected})
        original = self.source / "Audio/City.mp3"
        original.chmod(0o555)
        root = self.stage / "root"
        game = profile.install_assets(root, files)
        self.assertEqual(game, root / "opt/gtavc")
        self.assertEqual((game / "audio/city.mp3").read_bytes(), b"fixture")
        self.assertEqual((game / "audio/city.mp3").stat().st_mode & 0o777, 0o644)
        self.assertEqual(original.stat().st_mode & 0o777, 0o555)
        self.assertEqual({p.relative_to(game).as_posix() for p in game.rglob("*") if p.is_file()}, set(files))

    def test_source_links_collisions_and_incomplete_assets_fail_before_staging(self):
        link = self.source / "data/maps"
        link.symlink_to(self.base, target_is_directory=True)
        with self.assertRaisesRegex(ValueError, "symlink"):
            profile.asset_plan(self.source)
        link.unlink()
        link.symlink_to(self.base / "missing")
        with self.assertRaisesRegex(ValueError, "symlink"):
            profile.asset_plan(self.source)
        link.unlink()
        collision = self.add_asset("models/GTA3.IMG")
        with self.assertRaisesRegex(ValueError, "collision"):
            profile.asset_plan(self.source)
        collision.unlink()
        empty = self.add_asset("data/main.scm", b"")
        stage = Mock()
        for missing in (False, True):
            if missing:
                empty.unlink()
            with self.assertRaisesRegex(ValueError, "main.scm"):
                profile.build(stage, Path("unused"))
        stage.assert_not_called()
        self.assertFalse(self.image.exists())

    def test_target_stages_once_and_cleans_up_on_success_and_failure(self):
        def stage_runtime(root, game):
            self.assertEqual(root.parent.parent, self.stage)
            self.assertEqual(game, root / "opt/gtavc")
            self.assertTrue((game / "audio/sfx.raw").is_file())
            (game / "engine").write_bytes(b"fixture")

        def make_disk(command, **options):
            root = Path(command[command.index("--root") + 1])
            self.assertTrue((root / "opt/gtavc/engine").is_file())
            candidate = Path(command[command.index("--image") + 1])
            self.assertEqual(candidate.parent.parent, self.image.parent)
            self.assertEqual(candidate.parent.stat().st_mode & 0o777, 0o700)
            self.assertFalse(self.image.exists())
            candidate.write_bytes(b"finished")
            self.assertEqual(command[command.index("--fs") + 1], "ext4")
            self.assertTrue(options["check"])
            self.assertEqual(options["umask"], 0o077)

        runtime = Mock()
        runtime.stage.side_effect = stage_runtime
        with (patch.object(tools, "gtavc_runtime", runtime, create=True),
              patch.object(ninja_build, "stage_full_system") as stage,
              patch.object(profile.subprocess, "run", side_effect=make_disk) as disk):
            ninja_build.build_gtavc_image()
            stage.assert_called_once_with(ANY, include_linux_compat=False, filesystem="ext4")
            self.assertEqual(runtime.stage.call_count, 1)
            self.assertEqual(self.image.read_bytes(), b"finished")
            self.assertEqual(list(self.image.parent.iterdir()), [self.image])
            self.assertEqual(disk.call_count, 1)
            self.assertEqual(list(self.stage.iterdir()), [])
            runtime.stage.side_effect = ValueError("failed runtime")
            with self.assertRaisesRegex(SystemExit, "failed runtime"):
                ninja_build.build_gtavc_image()
            self.assertEqual(disk.call_count, 1)
            self.assertEqual(list(self.stage.iterdir()), [])

    def test_source_directory_changes_after_preflight_are_not_followed(self):
        files = profile.asset_plan(self.source)
        moved = self.base / "original"
        (self.source / "models").rename(moved)
        (self.source / "models").symlink_to(moved, target_is_directory=True)
        with self.assertRaises(OSError):
            profile.install_assets(self.stage / "root", files)
        self.assertFalse((self.stage / "root/opt/gtavc/models/gta3.img").exists())

    def test_output_parent_changed_during_staging_is_rejected(self):
        def redirect_output(root, game):
            self.image.parent.symlink_to(self.source, target_is_directory=True)

        runtime = Mock()
        runtime.stage.side_effect = redirect_output
        with (patch.object(tools, "gtavc_runtime", runtime, create=True),
              patch.object(profile.subprocess, "run") as disk):
            with self.assertRaisesRegex(ValueError, "symlink"):
                profile.build(Mock(), Path("unused"))
            disk.assert_not_called()
        self.assertEqual(list(self.stage.iterdir()), [])
        self.assertFalse((self.source / self.image.name).exists())

    def test_failed_disk_builder_cleans_partitions_and_preserves_existing_image(self):
        self.image.parent.mkdir()
        self.image.write_bytes(b"previous image")

        def fail(command, **options):
            candidate = Path(command[command.index("--image") + 1])
            candidate.write_bytes(b"partial")
            (candidate.parent / "partition.img").write_bytes(b"scratch")
            raise subprocess.CalledProcessError(1, command)

        with (patch.object(tools, "gtavc_runtime", Mock(), create=True),
              patch.object(profile.subprocess, "run", side_effect=fail)):
            with self.assertRaises(subprocess.CalledProcessError):
                profile.build(Mock(), Path("unused"))
        self.assertEqual(list(self.stage.iterdir()), [])
        self.assertEqual(list(self.image.parent.iterdir()), [self.image])
        self.assertEqual(self.image.read_bytes(), b"previous image")

    def test_interrupted_system_or_asset_copy_leaves_no_temporary_roots(self):
        with (patch.object(tools, "gtavc_runtime", Mock(), create=True),
              patch.object(profile.subprocess, "run") as disk):
            with self.assertRaises(KeyboardInterrupt):
                profile.build(Mock(side_effect=KeyboardInterrupt), Path("unused"))
            self.assertEqual(list(self.stage.iterdir()), [])
            with patch.object(profile.shutil, "copyfileobj", side_effect=OSError("full")):
                with self.assertRaisesRegex(OSError, "full"):
                    profile.build(Mock(), Path("unused"))
            self.assertEqual(list(self.stage.iterdir()), [])
            disk.assert_not_called()
        self.assertFalse(self.image.exists())

    def test_script_requires_explicit_inputs_before_importing_runtime(self):
        result = subprocess.run([sys.executable, "-B", str(ninja_build.__file__), "gtavc-image"],
                                env={**os.environ, "GTAVC_ROOT": ""}, cwd=self.base,
                                text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("GTAVC_ROOT", result.stderr)
        self.assertNotIn("Traceback", result.stderr)


if __name__ == "__main__":
    unittest.main()
