# SPDX-License-Identifier: Apache-2.0
"""Exercise the portable application fixture with synthetic files, no network or external tools."""
from contextlib import ExitStack
import hashlib
import io
from pathlib import Path
import stat
import struct
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zipfile

if __package__:
    from . import wine_productivity as apps
else:
    import wine_productivity as apps


class ProductivityEvidenceTests(unittest.TestCase):
    def test_files_must_be_written_by_the_expected_applications(self):
        import run_wine_productivity_qemu as runner
        files = {
            "wine-data/prefix/user.reg": b'[Software\\\\SimonTatham\\\\PuTTY\\\\Sessions\\\\xj380demo] 100\n'
                                         b'"HostName"="xj380.invalid"\n',
            "hello.txt": apps.ARCHIVE_TEXT,
            "letter.rtf": b"{\\rtf1 XJ380 Desktop Notes The quick brown fox jumps over the lazy dog. 0123456789}",
        }

        class Disk:
            def read_file(self, name, *limits):
                return files[name.removeprefix(runner.HOME + "/")]

        self.assertEqual(runner.verify(Disk())["status"], "PASS")
        for path, data in (("hello.txt", b"wrong"), ("letter.rtf", apps.LETTER),
                           ("wine-data/prefix/user.reg",
                            files["wine-data/prefix/user.reg"].replace(b" 100\n", b" 100\n[other]\n"))):
            with self.subTest(path=path), patch.dict(files, {path: data}), self.assertRaises(ValueError):
                runner.verify(Disk())


def pe(machine=0x8664, flags=0x22, magic=0x20b, subsystem=2):
    data = bytearray(512)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 60, 128)
    struct.pack_into("<4sH", data, 128, b"PE\0\0", machine)
    struct.pack_into("<HHH", data, 148, 240, flags, magic)
    struct.pack_into("<H", data, 220, subsystem)
    return bytes(data)


def reader(data):
    stream = io.BytesIO()
    with tarfile.open(mode="w:xz", fileobj=stream) as archive:
        member = tarfile.TarInfo("7zzs")
        member.size = len(data)
        archive.addfile(member, io.BytesIO(data))
    return stream.getvalue()


def writer(*members):
    stream = io.BytesIO()
    with zipfile.ZipFile(stream, "w") as archive:
        archive.writestr("FocusWriter.exe", pe())
        archive.writestr("Data/", b"")
        archive.writestr("platforms/qwindows.dll", b"Qt")
        archive.writestr("dictionaries/en_US.dic", b"words")
        archive.writestr("dictionaries/unused.dic", b"omitted")
        for member in members:
            archive.writestr(member, b"outside")
    return stream.getvalue()


class WineProductivityTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="wine-productivity-")
        self.addCleanup(temporary.cleanup)
        self.home = Path(temporary.name) / "test user"
        self.cache = Path(temporary.name) / "cache"
        self.home.mkdir()
        self.cache.mkdir()
        self.elf = b"\x7fELF\x02\x01" + bytes(12) + b"\x3e\x00"
        fixtures = {"7z2606-x64.exe": b"MZ self extracting archive",
                    "7z2606-linux-x64.tar.xz": reader(self.elf),
                    "putty-0.85.exe": pe(), "FocusWriter_1.9.1.zip": writer()}
        self.assertEqual(fixtures.keys(), apps.PACKAGES.keys())
        packages = {}
        for name, data in fixtures.items():
            (self.cache / name).write_bytes(data)
            packages[name] = (apps.PACKAGES[name][0], hashlib.sha256(data).hexdigest())
        patches = ExitStack()
        self.addCleanup(patches.close)
        patches.enter_context(patch.object(apps, "PACKAGES", packages))
        self.extract = patches.enter_context(
            patch.object(apps.subprocess, "check_output", side_effect=self.fake_reader)
        )
        self.download = patches.enter_context(
            patch.object(apps.urllib.request, "urlopen", side_effect=AssertionError("unexpected network access"))
        )

    def fake_reader(self, argv, **kwargs):
        executable, action, output, source, name = argv
        self.assertEqual(executable.read_bytes(), self.elf)
        self.assertEqual((action, output), ("x", "-so"))
        self.assertEqual(source.read_bytes(), (self.cache / "7z2606-x64.exe").read_bytes())
        self.assertFalse(kwargs.get("shell"))
        return pe() if name.endswith(".exe") else b"archive resource"

    def test_offline_stage_order_portable_resources_and_inputs(self):
        (self.home / "desktop").mkdir()
        entries = apps.stage(self.home, self.cache)
        self.assertEqual(entries, [{"label": "zip", "path": "zip/7zFM.exe"},
                                   {"label": "putty", "path": "putty/putty.exe"},
                                   {"label": "office", "path": "office/FocusWriter.exe"}])
        for entry in entries:
            self.assertEqual((self.home / entry["path"]).read_bytes(), pe())
        self.assertEqual(list((self.home / "desktop").iterdir()), [])
        self.assertFalse((self.home / "desktop_icons.dat").exists())
        self.assertTrue((self.home / "zip/7z.dll").is_file())
        self.assertTrue((self.home / "zip/7zG.exe").is_file())
        self.assertTrue((self.home / "office/Data").is_dir())
        self.assertEqual((self.home / "office/platforms/qwindows.dll").read_bytes(), b"Qt")
        self.assertEqual((self.home / "office/dictionaries/en_US.dic").read_bytes(), b"words")
        self.assertFalse((self.home / "office/dictionaries/unused.dic").exists())
        with zipfile.ZipFile(self.home / "sample.zip") as sample:
            self.assertEqual(sample.namelist(), ["hello.txt"])
            self.assertEqual(sample.read("hello.txt"), b"XJ380 archive test\r\n")
        self.assertIn(b"XJ380 office test", (self.home / "letter.rtf").read_bytes())
        self.assertFalse(any(p.name == "7zzs" for p in self.home.rglob("*")))

    def test_check_all_inputs_before_starting_the_linux_reader(self):
        package = self.cache / "FocusWriter_1.9.1.zip"
        original = package.rename(self.cache / "original")
        package.write_bytes(b"truncated")
        with self.assertRaisesRegex(ValueError, "checksum"):
            apps.stage(self.home, self.cache)
        package.unlink()
        package.symlink_to(original)
        with self.assertRaisesRegex(ValueError, "invalid"):
            apps.stage(self.home, self.cache)
        self.extract.assert_not_called()
        self.assertEqual(list(self.home.iterdir()), [])

    def test_never_execute_a_windows_reader(self):
        with self.assertRaisesRegex(ValueError, "Linux"):
            apps.unpack_seven(self.home, b"archive", reader(pe()))
        self.extract.assert_not_called()

    def test_reject_symlinks_and_existing_user_data(self):
        (self.home / "letter.rtf").write_bytes(b"do not replace")
        with self.assertRaisesRegex(ValueError, "existing user file"):
            apps.stage(self.home, self.cache)
        self.assertEqual((self.home / "letter.rtf").read_bytes(), b"do not replace")
        (self.home / "letter.rtf").unlink()
        (self.home / "zip").symlink_to(self.cache)
        with self.assertRaisesRegex(ValueError, "existing user file"):
            apps.stage(self.home, self.cache)
        self.assertFalse((self.cache / "7zFM.exe").exists())
        self.extract.assert_not_called()

    def test_reject_unsafe_writer_archive_members(self):
        link = zipfile.ZipInfo("link")
        link.external_attr = (stat.S_IFLNK | 0o777) << 16
        for name in ("/absolute", "../escape", "dir\\file", "C:/file", "focuswriter.EXE", link):
            with self.subTest(name=name), tempfile.TemporaryDirectory(dir=self.home) as target:
                with self.assertRaisesRegex(ValueError, "unsafe"):
                    apps.unpack_writer(Path(target), writer(name))
                self.assertFalse((self.home / "escape").exists())

    def test_reject_wrong_executable_abi(self):
        path = self.home / "application.exe"
        for data in (b"MZ", pe(machine=0x14c), pe(machine=0xaa64), pe(flags=0x2022),
                     pe(flags=0x20), pe(magic=0x10b), pe(subsystem=3)):
            path.write_bytes(data)
            with self.assertRaises(ValueError):
                apps.check_gui(path)

    def test_fetch_checks_download_before_publishing_and_reuses_verified_cache(self):
        apps.fetch(self.cache)
        self.download.assert_not_called()
        path = self.cache / "putty-0.85.exe"
        data = path.read_bytes()
        path.unlink()
        self.download.side_effect = [io.BytesIO(b"wrong"), io.BytesIO(data)]
        with self.assertRaisesRegex(ValueError, "checksum"):
            apps.fetch(self.cache)
        self.assertFalse(path.exists())
        apps.fetch(self.cache)
        self.assertEqual(path.read_bytes(), data)


if __name__ == "__main__":
    unittest.main()
