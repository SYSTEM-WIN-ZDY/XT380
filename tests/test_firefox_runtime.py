# SPDX-License-Identifier: Apache-2.0
"""Test packaging with small archives. No download, VM or privileged mounts."""
import io
import json
import os
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import Mock, patch

from tools import firefox_runtime as firefox, ninja_build


class FirefoxRuntimeTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="xj380-firefox-test-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.lock = firefox.load_lock()
        self.archive = self.root / self.lock["archive"]

    def package(self, name, kind=tarfile.REGTYPE):
        entry = tarfile.TarInfo(name)
        entry.type, entry.mode = kind, 0o6777
        data = b"test payload" if entry.isfile() else b""
        if entry.islnk() or entry.issym():
            entry.linkname = "/etc/passwd"
        entry.size = len(data)
        with tarfile.open(self.archive, "w:xz") as output:
            output.addfile(entry, io.BytesIO(data))
        self.lock["sha256"] = firefox.terminal.digest(self.archive)

    def test_lock_restricts_bundle_and_distribution(self):
        path = self.root / "lock.json"
        for key, value in (("archive", "../firefox.tar.xz"), ("version", "nightly"), ("url", "http://untrusted/"),
                           ("release_image_inclusion", True), ("sha256", "Z" * 64)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                path.write_text(json.dumps({**self.lock, key: value}))
                firefox.load_lock(path)

    def test_reject_corruption_before_extraction(self):
        self.package("firefox/firefox")
        self.archive.write_bytes(b"truncated")
        with self.assertRaisesRegex(ValueError, "corrupt"):
            firefox.unpack(self.root, self.archive, self.lock)
        self.assertFalse((self.root / "apps").exists())

    def test_reject_traversal_links_devices_and_symlink_parents(self):
        for i, (name, kind) in enumerate((("firefox/../escape", tarfile.REGTYPE), ("/firefox/bin", tarfile.REGTYPE),
                                          ("other/bin", tarfile.REGTYPE), ("firefox/link", tarfile.SYMTYPE),
                                          ("firefox/hardlink", tarfile.LNKTYPE), ("firefox/dev", tarfile.CHRTYPE))):
            with self.subTest(name=name), self.assertRaises(ValueError):
                self.package(name, kind)
                firefox.unpack(self.root / str(i), self.archive, self.lock)
        self.package("firefox/bin")
        (self.root / "apps").symlink_to(self.root)
        with self.assertRaisesRegex(ValueError, "symlink"):
            firefox.unpack(self.root, self.archive, self.lock)

    def test_extraction_normalizes_mode_and_rejects_wrong_identity(self):
        self.package("firefox/firefox")
        hashes = firefox.unpack(self.root, self.archive, self.lock)
        binary = self.root / "apps/firefox/firefox"
        self.assertEqual(binary.stat().st_mode & 0o7777, 0o755)
        self.assertEqual(hashes, {"firefox": firefox.terminal.digest(binary)})
        with patch.object(firefox, "load_lock", return_value=self.lock), self.assertRaisesRegex(ValueError, "identity"):
            firefox.stage(self.root / "second", self.root)

    def test_web_fonts_use_normal_linux_paths_without_changing_native_config(self):
        config = self.root / "etc/fonts/fonts.conf"
        config.parent.mkdir(parents=True)
        original = (firefox.ROOT / "resources/linux-gui/fonts.conf").read_bytes()
        config.write_bytes(original)
        source = self.root / "system/resources/font"
        source.mkdir(parents=True)
        for name in firefox.FONTS:
            (source / name).write_bytes(name.encode())
        firefox.stage_fonts(self.root)
        self.assertEqual(config.read_bytes(), original)
        self.assertIn(b"<dir>/usr/share/fonts/xj380</dir>", config.with_name("firefox.conf").read_bytes())
        for name in firefox.FONTS:
            alias = self.root / "usr/share/fonts/xj380" / name
            self.assertFalse(alias.is_symlink())
            self.assertTrue(alias.samefile(source / name))

    def test_preserve_image_profiles_and_refuse_foreign_images(self):
        image = self.root / "ff.img"
        system = Mock()
        disk = Mock(side_effect=lambda root, path: path.write_bytes(b"disk"))
        with patch.object(firefox, "stage_desktop", return_value={"elf_roots": 2}) as stage:
            firefox.ensure_image(image, {"kernel": "1"}, system, disk)
            image.write_bytes(b"user profile")
            firefox.ensure_image(image, {"kernel": "1"}, system, disk)
            self.assertEqual(system.call_count, 1)
            self.assertEqual(disk.call_count, 1)
            self.assertEqual(stage.call_count, 1)
            with self.assertRaisesRegex(ValueError, "outdated"):
                firefox.ensure_image(image, {"kernel": "2"}, system, disk)
            image.with_name(image.name + ".firefox.json").unlink()
            with self.assertRaisesRegex(ValueError, "unmanaged"):
                firefox.ensure_image(image, {}, system, disk)
            self.assertEqual(image.read_bytes(), b"user profile")
            for path in (firefox.ROOT / "XJ380.img", self.root / "link.img"):
                if path.parent == self.root:
                    path.symlink_to(image)
                with self.assertRaisesRegex(ValueError, "refusing"):
                    firefox.ensure_image(path, {}, system, disk)

    def test_launcher_and_vm_use_ordinary_desktop_without_network(self):
        entry = (firefox.RESOURCES / "Firefox.desktop").read_text()
        shortcut = json.loads((firefox.RESOURCES / "Firefox.jlo").read_text())
        self.assertEqual(shortcut["Path"], "/apps/Firefox.desktop")
        self.assertIn("Icon=" + shortcut["Icon"], entry)
        self.assertIn("FONTCONFIG_FILE=/etc/fonts/firefox.conf", entry)
        self.assertIn("MOZ_ENABLE_WAYLAND=0 /apps/firefox/firefox file:///apps/firefox-tests/index.html", entry)
        self.assertNotIn("sandbox", entry.lower())
        with patch.dict(os.environ, {"FIREFOX_ACCEL": "tcg", "FIREFOX_CPUS": "3", "VSCODE_CPUS": "2",
                                     "FIREFOX_NETWORK": "none"}):
            args = ninja_build.firefox_qemu_command(self.root / "disk.img", self.root / "log")
            os.environ["FIREFOX_NETWORK"] = "user"
            online = ninja_build.firefox_qemu_command(self.root / "disk.img", self.root / "log")
            self.assertEqual(online[online.index("-nic") + 1], "user,model=e1000")
            os.environ["FIREFOX_NETWORK"] = "anything-else"
            with self.assertRaises(ValueError):
                ninja_build.firefox_qemu_command(self.root / "disk.img", self.root / "log")
        self.assertEqual(args[args.index("-nic") + 1], "none")
        self.assertEqual(args[args.index("-smp") + 1], "3")
        self.assertNotIn("-netdev", args)


if __name__ == "__main__":
    unittest.main()
