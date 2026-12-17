# SPDX-License-Identifier: Apache-2.0
"""Check the third-party desktop exercise without fetching or executing a PE."""
import hashlib
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import Mock, call, patch
import zipfile

import run_wine_apps_qemu as apps


class WineApplicationsTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def package(self, file, name):
        archive = self.root / file
        with zipfile.ZipFile(archive, "w") as bundle:
            bundle.writestr(name, b"application")
            bundle.writestr("settings/data", b"resources")
        return hashlib.sha256(archive.read_bytes()).hexdigest()

    def test_only_test_desktop_has_applications(self):
        (self.root / "system/config").mkdir(parents=True)
        files = [(archive, directory, name, self.package(archive, name))
                 for archive, directory, name, _ in apps.PACKAGES]
        with patch.object(apps, "PACKAGES", files):
            apps.seed(self.root, self.root)
        home = self.root / apps.HOME[1:]
        layout = (home / "desktop_icons.dat").read_bytes()
        self.assertEqual(struct.unpack_from("<III", layout), (0x49434f4e, 1, 2))
        for i, (_, label, name, _) in enumerate(files):
            self.assertEqual((home / label / name).read_bytes(), b"application")
            self.assertEqual((home / label / "settings/data").read_bytes(), b"resources")
            self.assertIn(f"{apps.HOME}/{label}/{name}", (home / "desktop" / (label + ".jlo")).read_text())
            self.assertEqual(struct.unpack_from("<i", layout, 12 + 260 * i + 256)[0], 62 + i)
        self.assertFalse((self.root / "apps").exists())
        self.assertFalse((home / ".bashrc").exists())
        self.assertNotEqual((home / "code.py").read_bytes(), apps.edited("123456"))

    def test_bad_hash_and_unsafe_names_cannot_escape(self):
        archive = self.root / "app.zip"
        destination = self.root / "unpacked"
        for name in ("/absolute", "../outside", "dir\\file"):
            digest = self.package(archive.name, name)
            with self.assertRaisesRegex(ValueError, "checksum"):
                apps.unpack(archive, destination, "0" * 64)
            with self.assertRaisesRegex(ValueError, "unsafe"):
                apps.unpack(archive, destination, digest)
            self.assertFalse(destination.exists())
            self.assertFalse((self.root / "outside").exists())

    def test_pdf_object_offsets_and_page_detection(self):
        pdf = apps.sample_pdf()
        offset = int(pdf.split(b"startxref\n")[1].splitlines()[0])
        xref = pdf[offset:].splitlines()
        self.assertEqual(xref[:2], [b"xref", b"0 8"])
        for index in range(1, 8):
            self.assertTrue(pdf[int(xref[index + 2][:10]):].startswith(f"{index} 0 obj".encode()))
        self.assertEqual(pdf.count(b"/Type /Page "), 2)
        first = bytes.fromhex("194ccc")
        self.assertIsNone(apps.document_region(first * 150, 1280, first))
        self.assertIsNone(apps.document_region((first * 100 + b"abc") * 600, 1280, first))
        pixels = b"abc" * 1287 + first * 48000
        self.assertEqual(apps.document_region(pixels, 1280, first), (7, 1))
        self.assertIsNone(apps.document_region(pixels, 1280, bytes.fromhex("e56619")))

    def test_reader_retries_a_rejected_path_before_checking_pages(self):
        vm, disk = Mock(), Mock()
        events = []
        keys = []
        dialog = None
        rejected = False

        def window(index, size):
            _, directory, name, _ = apps.PACKAGES[index]
            events.append(f"argv[4]={apps.HOME}/{directory}/{name}\nWAYLAND_FRAME surface=3 size={size} ")

        def click(x, y, double=False):
            events.append(f"mouse: click release pos={x},{y}\n")
            if double:
                window(1, "585x734")

        def press(key):
            nonlocal dialog, rejected
            keys.append(key)
            if key == "ctrl-o":
                dialog = "660x488" if keys.count(key) == 1 else "557x360"
                events.append(f"WAYLAND_FRAME surface=4 size={dialog} ")
            elif key == "ret" and dialog == "557x360" and not rejected:
                rejected = True
                events.append("WAYLAND_FRAME surface=5 size=167x82 ")
            elif key == "c" and not dialog:
                events.append("WAYLAND_FRAME surface=6 size=204x171 ")
            elif key == "esc" and dialog:
                events.append("WAYLAND_WINDOW_FRAMES surface=5 frames=2 ")
            elif key == "ret" and dialog:
                dialog = None
                events.append("WAYLAND_WINDOW_FRAMES surface=4 frames=3 ")

        window(0, "1016x666")
        vm.serial.side_effect = vm.healthy.side_effect = lambda: "".join(events)
        vm.click.side_effect = click
        vm.key.side_effect = press
        blue = bytes.fromhex("194ccc") * 50000
        orange = bytes.fromhex("e56619") * 50000
        pages = [(1280, 768, b"abc" * (1280 * 200) + pixels)
                 for pixels in (blue + orange, blue, orange, blue)]
        with patch.object(apps.time, "sleep"), patch.object(apps, "read_ppm", side_effect=pages):
            apps.exercise(vm, disk, "123456", 1)
        disk.contains.assert_called_once_with(apps.HOME + "/code.py", apps.edited("123456"))
        vm.screenshot.assert_has_calls([call("reader-open-path-error-1"), call("document"),
                                       call("first"), call("last"), call("back")])
        self.assertEqual(keys.count("esc"), 3)
        self.assertEqual(keys.count("shift-semicolon"), 3)
        vm.screenshot.assert_any_call("completion")
        vm.text.assert_any_call("lass")
        start = vm.method_calls.index(call.key("c"), vm.method_calls.index(call.key("ctrl-end")))
        end = vm.method_calls.index(call.text("lass"))
        self.assertLess(start, end)
        self.assertFalse(any(c[0] == "click" for c in vm.method_calls[start:end]))
        self.assertEqual(keys.count("backslash"), 6)
        self.assertEqual(keys[-4:], ["ctrl-2", "home", "end", "home"])
