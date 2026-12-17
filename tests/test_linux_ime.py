# SPDX-License-Identifier: Apache-2.0
"""Offline GTK input-module packaging and local desktop image identity."""
import hashlib
import io
import json
from pathlib import Path
import shlex
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from tools import linux_desktop_runtime as desktop, linux_ime as ime


class LinuxImeTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="xj380-linux-ime-test-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.package = next(p for p in desktop.graphics_lock()["packages"] if p["name"] == "gtk+3")

    def test_cache_lists_only_reviewed_modules_in_gtk_selection_order(self):
        modules = []
        for record in ime.MODULE_CACHE.decode().strip().split("\n\n"):
            path, info = [shlex.split(line) for line in record.splitlines() if not line.startswith("#")]
            self.assertEqual(len(info), 5)
            modules.append((path, info[0], info[-1]))
        self.assertEqual(modules, [(["/" + ime.XJ380], "xj380", "*"), (["/" + ime.WAYLAND], "wayland", "*")])

    def test_header_discovery_has_no_download_or_host_link_flags(self):
        with patch.object(ime.shutil, "which", return_value="/usr/bin/pkg-config"), \
                patch.object(ime.subprocess, "run", return_value=subprocess.CompletedProcess(
                    [], 0, '-I"/usr/include/gtk sdk" -pthread\n')) as run:
            self.assertEqual(ime.gtk_cflags(), ["-I/usr/include/gtk sdk", "-pthread"])
            self.assertEqual(run.call_args.args[0], ["pkg-config", "--cflags", "gtk+-3.0"])
        with patch.object(ime.shutil, "which", return_value=None), patch.object(ime, "SDK", self.root):
            with self.assertRaisesRegex(FileNotFoundError, "GTK 3 development"):
                ime.gtk_cflags()
            header = self.root / "include/gtk-3.0/gtk/gtk.h"
            header.parent.mkdir(parents=True)
            header.touch()
            flags = ime.gtk_cflags()
            self.assertIn("-I" + str(self.root / "include/gtk-3.0"), flags)
            self.assertTrue(all(flag.startswith("-I" + str(self.root)) for flag in flags))

    def test_no_host_library_fallback(self):
        with patch.object(ime.subprocess, "run") as run:
            with self.assertRaisesRegex(FileNotFoundError, "libgtk-3"):
                ime.build_module(self.root)
            run.assert_not_called()

    def test_reviewed_member_and_license_are_required(self):
        archive = self.root / self.package["archive"]
        with tarfile.open(archive, "w") as members:
            for path in (ime.WAYLAND, ime.GTK + "/immodules/im-xim.so"):
                entry = tarfile.TarInfo("./" + path)
                entry.size = 4
                members.addfile(entry, io.BytesIO(b"test"))
        self.package["sha256"] = ime.terminal.digest(archive)
        with patch.object(ime.terminal, "package_command", return_value=["cat", archive]) as command:
            with self.assertRaisesRegex(ValueError, "unreviewed"):
                ime.wayland_module(self.root, dict(self.package, license_choice="unknown"))
            command.assert_not_called()
            with self.assertRaisesRegex(ValueError, "reviewed binary"):
                ime.wayland_module(self.root, self.package)
            with patch.object(ime, "WAYLAND_SHA256", hashlib.sha256(b"test").hexdigest()), \
                    patch.object(ime, "Elf") as elf:
                elf.return_value.needed = list(ime.WAYLAND_NEEDED)
                self.assertEqual(ime.wayland_module(self.root, self.package), b"test")
                elf.return_value.needed.append("unreviewed.so")
                with self.assertRaisesRegex(ValueError, "reviewed binary"):
                    ime.wayland_module(self.root, self.package)
            archive.write_bytes(b"damaged")
            with self.assertRaisesRegex(ValueError, "damaged"):
                ime.wayland_module(self.root, self.package)

    def test_guest_closure_and_manifest_include_both_modules(self):
        lock = {"packages": [self.package]}
        programs = ["/" + ime.XJ380, "/" + ime.WAYLAND]
        with patch.object(ime, "wayland_module", return_value=b"wayland"), \
                patch.object(ime, "build_module", return_value=b"xj380"), \
                patch.object(ime, "validate_closure", return_value={name: [] for name in programs}) as verify:
            ime.stage(self.root, self.root / "cache", lock)
            verify.assert_called_once_with(self.root, programs, ime.terminal.library_search(ime.terminal.load_lock()))
        manifest = json.loads((self.root / ime.MANIFEST).read_text())
        self.assertFalse(manifest["release_image_inclusion"])
        self.assertFalse(manifest["native_os_linkage"])
        self.assertEqual(set(manifest["files"]), {*programs, "/" + ime.CACHE})
        for name, digest in manifest["files"].items():
            self.assertEqual(ime.terminal.digest(self.root / name.lstrip("/")), digest)
        self.assertEqual((self.root / ime.CACHE).read_bytes(), ime.MODULE_CACHE)

    def test_ime_source_changes_preserve_existing_profiles(self):
        self.assertTrue({ime.SOURCE, ime.UTF8, Path(ime.__file__)} <= set(ime.INPUTS))
        source = self.root / "im-xj380.c"
        with patch.object(ime, "INPUTS", (source,)):
            for product in ("QQ", "Firefox"):
                image = self.root / (product + ".img")
                build = Mock(side_effect=lambda root, path: path.write_bytes(b"profile"))
                source.write_bytes(b"initial")
                desktop.ensure_image(product, image, {}, Mock(), build, lambda root: {}, ())
                source.write_bytes(b"changed")
                with self.assertRaisesRegex(ValueError, "outdated"):
                    desktop.ensure_image(product, image, {}, Mock(), build, lambda root: {}, ())
                self.assertEqual(image.read_bytes(), b"profile")
                build.assert_called_once()


if __name__ == "__main__":
    unittest.main()
