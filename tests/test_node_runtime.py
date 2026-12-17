"""Exercise archive trust boundaries and immutable upstream runtime contents."""
import hashlib
import io
import json
from pathlib import Path
import tarfile
import tempfile
import unittest

from tools import node_runtime


class NodeRuntimeTests(unittest.TestCase):
    def package(self, work, entries):
        archive = work / "node.tar.xz"
        prefix = "node-v24.22.3-linux-x64/"
        with tarfile.open(archive, "w:xz") as stream:
            for name, content in entries:
                entry = tarfile.TarInfo(prefix + name)
                entry.mode = 0o755 if name.startswith("bin/") else 0o444
                if isinstance(content, tuple):
                    entry.type, entry.linkname = tarfile.SYMTYPE, content[0]
                    stream.addfile(entry)
                else:
                    entry.size = len(content)
                    stream.addfile(entry, io.BytesIO(content))
        return {"schema": 1, "architecture": "x86_64", "version": "24.22.3", "home": "usr/lib/nodejs/node-24",
                "archive": archive.name, "sha256": hashlib.sha256(archive.read_bytes()).hexdigest(), "packages": []}

    def test_bad_hash_cannot_replace_installed_node(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            lock = self.package(work, [("bin/node", b"new")])
            lock["sha256"] = "0" * 64
            installed = work / "root" / lock["home"] / "bin/node"
            installed.parent.mkdir(parents=True)
            installed.write_bytes(b"existing")
            with self.assertRaisesRegex(ValueError, "missing or damaged"):
                node_runtime.stage(work / "root", work, work, lock)
            self.assertEqual(installed.read_bytes(), b"existing")

    def test_unchanged_binary_links_licenses_and_restage(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            lock = self.package(work, [("bin/node", b"original upstream binary"), ("LICENSE", b"upstream notices"),
                                       ("lib/node_modules/npm/bin/npm-cli.js", b"#!/usr/bin/env node\n"),
                                       ("bin/npm", ("../lib/node_modules/npm/bin/npm-cli.js",)),
                                       ("bin/npx", ("npm",))])
            root = work / "root"
            for _ in range(2):
                node_runtime.stage(root, work, work, lock)
            self.assertEqual((root / "usr/bin/node").read_bytes(), b"original upstream binary")
            self.assertEqual((root / lock["home"] / "LICENSE").stat().st_mode & 0o777, 0o444)
            manifest = json.loads((root / node_runtime.MANIFEST).read_text())
            self.assertEqual(manifest["runtime"], lock)
            (root / "usr/bin/node").write_bytes(b"damaged")
            with self.assertRaisesRegex(ValueError, "content mismatch"):
                node_runtime.validate(root, lock)

    def test_archive_paths_and_link_targets_cannot_escape(self):
        for name, content in (("../../outside", b"bad"), ("bin/node", ("/outside",)),
                              ("bin/node", ("../../../outside",)),
                              ("bad-parent", ("/tmp",))):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as temporary:
                work = Path(temporary)
                lock = self.package(work, [(name, content)])
                with self.assertRaises(ValueError):
                    node_runtime.stage(work / "root", work, work, lock)
                self.assertFalse((work / "outside").exists())

    def test_staging_refuses_existing_symlink_parents(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            lock = self.package(work, [("bin/node", b"bad")])
            root, outside = work / "root", work / "outside"
            outside.mkdir()
            root.mkdir()
            (root / "usr").symlink_to(outside)
            with self.assertRaisesRegex(ValueError, "symlink parent"):
                node_runtime.stage(root, work, work, lock)
            self.assertEqual(list(outside.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
