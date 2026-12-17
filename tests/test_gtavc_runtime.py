# SPDX-License-Identifier: Apache-2.0
"""Offline checks with a synthetic reVC bundle and a shell-only desktop session."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from tools import gtavc_deps as deps, gtavc_engine as engine, gtavc_runtime as runtime


class RuntimeTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.locked = {name: hashlib.sha256(name.encode()).hexdigest() for name in runtime.locked_files()}
        overrides = patch.object(runtime, "locked_files", return_value=self.locked)
        overrides.start()
        self.addCleanup(overrides.stop)

    def bundle(self, *, revision=engine.REVC, omit=None, extra=None):
        names = {"reVC", "reVC.LICENSE", "librw.LICENSE", "gamefiles/TEXT/american.gxt",
                 "gamefiles/models/generic.txd", "licenses/Creative-Labs.txt", "gamefiles/gtavc.png", *self.locked}
        files = {name: hashlib.sha256(name.encode()).hexdigest() for name in names if name != omit}
        if extra:
            files[extra] = files["reVC"]
        manifest = json.dumps({"revc": revision, "librw": engine.LIBRW, "files": files}).encode()
        key = hashlib.sha256(manifest).hexdigest()
        bundle = self.root / "bundles" / key
        for name in names:
            path = bundle / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(name)
        (bundle / "manifest.json").write_bytes(manifest)
        (self.root / "current").write_text(key + "\n")
        return bundle

    def test_bundle_checks_content_and_manifest(self):
        bundle = self.bundle()
        self.assertEqual(runtime.verified_bundle(self.root)[0], bundle)
        (bundle / "reVC").write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "modified"):
            runtime.verified_bundle(self.root)
        (bundle / "manifest.json").write_text("{}")
        with self.assertRaisesRegex(ValueError, "manifest"):
            runtime.verified_bundle(self.root)

    def test_bundle_rejects_wrong_revision_missing_library_and_aliased_files(self):
        for options in ({"revision": "0" * 40}, {"omit": "lib/" + engine.LIBS[0]}, {"extra": "gamefiles/../reVC"}):
            with self.subTest(options=options), self.assertRaises(ValueError):
                self.bundle(**options)
                runtime.verified_bundle(self.root)
        binary = self.bundle() / "reVC"
        binary.rename(self.root / "copy")
        binary.symlink_to(self.root / "copy")
        with self.assertRaisesRegex(ValueError, "unsafe"):
            runtime.verified_bundle(self.root)

    def test_different_dependency_profile_requires_rebuild(self):
        self.bundle()
        self.locked["lib/" + engine.LIBS[0]] = "1" * 64
        with self.assertRaisesRegex(ValueError, "locked"):
            runtime.verified_bundle(self.root)

    def test_cache_stays_outside_installation(self):
        for game, cache in (("game", "game/temp"), ("sdk/game", "sdk"), ("game", "game")):
            with patch.dict(os.environ, GTAVC_ROOT=str(self.root / game), GTAVC_CACHE=str(self.root / cache)):
                with self.assertRaisesRegex(ValueError, "separate"):
                    engine.cache_dir()

    def test_lock_and_corrupt_cache_fail_before_unpack(self):
        lock = deps.load_lock()
        self.assertEqual(set(lock["runtime"]), set(engine.LIBS))
        archive = lock["packages"][0]["archive"]
        (self.root / archive).write_bytes(b"corrupt")
        with patch.object(deps, "read_package") as unpack, self.assertRaisesRegex(ValueError, "damaged"):
            deps.extract(self.root, self.root / "sdk")
        unpack.assert_not_called()
        lock["packages"][0]["archive"] = "../" + archive
        fixture = self.root / "lock.json"
        fixture.write_text(json.dumps(lock))
        with patch.object(deps, "LOCK", fixture), self.assertRaisesRegex(ValueError, "dependency record"):
            deps.load_lock()

    def launch(self, **environment):
        # Relocate all absolute game paths and intercept exec before LD_PRELOAD
        # can reach a host executable. Keep the actual Bash profile logic.
        profile = (runtime.PROFILE / "gtavc").read_text().replace("/opt/gtavc", '"$GAME"')
        probe = '''exec() {
    [[ $1 = ./reVC && $PWD = "$GAME" && $ALSOFT_DRIVERS = oss && $XDG_SESSION_TYPE = x11 ]]
    [[ ! -v WAYLAND_DISPLAY && ! -v WAYLAND_SOCKET && $LD_LIBRARY_PATH = "$GAME/lib" ]]
    printf '%s\\n' "$GTAVC_USER" "$GTAVC_INI"
}
'''
        env = dict(GAME=str(self.root), HOME=str(self.root / "Player One"), DISPLAY=":100",
                   XAUTHORITY="fixture", WAYLAND_DISPLAY="wayland-0", WAYLAND_SOCKET="3")
        return subprocess.run(["bash", "-c", probe + profile], env={**env, **environment},
                              cwd=self.root, text=True, capture_output=True, timeout=5)

    def test_launcher_creates_private_defaults_and_preserves_changes(self):
        home = self.root / "Player One"
        home.mkdir()
        ini = home / ".reVC.ini"
        result = self.launch()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines(), [str(home / ".gtavc"), str(ini)])
        self.assertEqual(ini.stat().st_mode & 0o777, 0o600)
        self.assertIn("Windowed=1", ini.read_text().splitlines())
        ini.write_text("[VideoMode]\nWidth=1024\n")
        result = self.launch()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(ini.read_text(), "[VideoMode]\nWidth=1024\n")

    def test_launcher_rejects_missing_session_and_invalid_home(self):
        (self.root / "Player One").mkdir()
        for env in ({"DISPLAY": ""}, {"XAUTHORITY": ""}, {"HOME": ""}, {"HOME": "."},
                    {"HOME": str(self.root / "missing")}):
            with self.subTest(env=env):
                result = self.launch(**env)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(result.stdout)
                self.assertTrue(result.stderr)
        self.assertFalse(list(self.root.rglob(".reVC.ini")))


if __name__ == "__main__":
    unittest.main()
