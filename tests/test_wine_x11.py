# SPDX-License-Identifier: Apache-2.0
"""Check Wine's X11 extension selection without downloading or installing packages."""
import io
import json
from pathlib import Path
import subprocess
import tarfile
import tempfile
import unittest
from unittest.mock import patch

from tools import wine_runtime as wine, wine_x11 as overlay


class WineX11Tests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="wine-x11-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name) / "stage"

    def test_fetch_only_the_seven_packages_and_their_notices(self):
        with patch.object(overlay.glx, "fetch") as fetch:
            overlay.fetch()
        cache, selected = fetch.call_args.args
        self.assertEqual(cache, overlay.glx.CACHE)
        self.assertEqual(set(selected["files"]), {
            "usr/lib/libXrender.so.1", "usr/lib/libXfixes.so.3", "usr/lib/libXcursor.so.1",
            "usr/lib/libXi.so.6", "usr/lib/libXrandr.so.2", "usr/lib/libXinerama.so.1",
            "usr/lib/libXxf86vm.so.1"})
        self.assertEqual(len(overlay.glx.inputs(selected)), 14)
        self.assertEqual({p["name"] for p in selected["packages"]},
                         {s["package"] for s in selected["files"].values()})
        for package in selected["packages"]:
            self.assertEqual(package["license_choice"], "MIT")
            self.assertEqual(len(package["required_notices"]), 1)
            self.assertTrue(package["required_notices"][0].endswith("/COPYING"))

    def test_reject_changed_lock_and_unsafe_root_before_extraction(self):
        lock = overlay.glx.load_lock()
        path = self.root.with_name("lock.json")
        self.root.symlink_to(self.root.parent)
        with self.assertRaisesRegex(ValueError, "isolated"):
            overlay.stage(self.root)
        with patch.object(overlay, "LOCK", path), patch.object(overlay.x11, "payload") as payload:
            for update in ({"base_x11_lock_sha256": "0" * 64}, {"files": {}}, {"source_reviews": []}):
                path.write_text(json.dumps({**lock, **update}))
                with self.assertRaises(ValueError):
                    overlay.stage(self.root.parent)
            payload.assert_not_called()

    def test_real_offline_libraries_notices_and_mixed_search_paths(self):
        base = overlay.x11.load_lock()
        xext = next(p for p in wine.load_lock()["packages"] if p["name"] == "libxext6")
        archive = wine.CACHE / xext["archive"]
        for cache, lock in ((overlay.x11.CACHE, base), (overlay.glx.CACHE, overlay._selection())):
            if any(not (cache / p["archive"]).is_file() for p in overlay.glx.inputs(lock)):
                self.skipTest("optional X11 packages are not cached")
        if not archive.is_file():
            self.skipTest("optional Wine libXext package is not cached")

        # Reproduce the base library layout without staging the large PE tree.
        terminal = overlay.terminal
        for name, data in overlay.x11.payload(overlay.x11.CACHE, base).items():
            if name.startswith("usr/lib/"):
                terminal.replace_file(self.root, name, data, 0o755)
        (self.root / "lib64").symlink_to("usr/lib")
        manifest = self.root / overlay.LEGAL / "MANIFEST.json"
        with self.assertRaisesRegex(ValueError, "missing dependency libXext"):
            overlay.stage(self.root)
        self.assertFalse(manifest.exists())
        self.assertEqual(terminal.digest(archive), xext["sha256"])
        data = subprocess.check_output(terminal.package_command(xext, archive))
        with tarfile.open(fileobj=io.BytesIO(data)) as package:
            source, soname = wine.LIBRARIES["libxext6"]
            binary = package.extractfile("./" + wine.LIB + "/" + source).read()
        terminal.replace_file(self.root, wine.LIB + "/" + soname, binary, 0o755)
        report = overlay.stage(self.root)
        self.assertEqual(report, overlay.stage(self.root))
        self.assertEqual((report["libraries"], report["files"]), (7, 14))
        self.assertEqual(report["sha256"], terminal.digest(manifest))
        metadata = json.loads(manifest.read_text())
        self.assertEqual(report["elf_objects"], len(metadata["closure"]))
        self.assertIn("/" + wine.LIB + "/" + soname, metadata["closure"]["/usr/lib/libXrandr.so.2"])
        for name, digest in metadata["files"].items():
            self.assertEqual(terminal.digest(self.root / name), digest)
        for package in metadata["packages"]:
            for notice in package["required_notices"]:
                self.assertIn(overlay.LEGAL + notice, metadata["files"])
        self.assertFalse((self.root / "usr/lib/libGLX_mesa.so.0").exists())
        self.assertFalse((self.root / "usr/lib/dri").exists())
        (self.root / "usr/lib/libXi.so.6").write_bytes(b"unrelated library")
        with self.assertRaisesRegex(ValueError, "conflicting"):
            overlay.stage(self.root)


if __name__ == "__main__":
    unittest.main()
