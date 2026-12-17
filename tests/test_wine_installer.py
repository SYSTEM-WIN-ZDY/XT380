# SPDX-License-Identifier: Apache-2.0
"""Exercise Wine ISO admission with tiny synthetic PAK records, without building an ISO."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from tools import wine_installer as wine

ROOT = Path(__file__).resolve().parents[1]
pak = wine.index.encoder


def desktop():
    records = {path: pak.Entry(path, pak.REGULAR, b"data", 0o755 if path in wine.COMMANDS else 0o644)
               for path in wine.COMMANDS + wine.FILES}
    records.update({path: pak.Entry(path, pak.SYMLINK, target, 0o777) for path, target in wine.LINKS.items()})
    for path in list(records):
        while path != b"/":
            path = path.rsplit(b"/", 1)[0] or b"/"
            records.setdefault(path, pak.Entry(path, pak.DIRECTORY, mode=0o755))
    return records


class WineInstallerTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="xj380-wine-preflight-")
        self.addCleanup(work.cleanup)
        self.work = Path(work.name)
        self.boot = self.work / "boot"
        (self.boot / "EFI/XJ380").mkdir(parents=True)
        self.efi = self.boot / "EFI/XJ380/BOOTX64.EFI"
        self.kernel = self.boot / "EFI/XJ380/kernel.krl"
        self.efi.write_bytes(b"MZ" + bytes(126))
        self.kernel.write_bytes(b"\x7fELF" + bytes(252))
        self.root = self.work / "root.pak"
        self.root.write_bytes(pak.LEGACY_MAGIC + bytes(8))
        self.payload = self.work / "system.pak"
        self.stage = self.work / "stage"
        self.stage.mkdir()
        (self.stage / "sentinel").write_bytes(b"existing stage")
        self.normal = self.work / "XJ380-installer.iso"
        self.output = self.work / "XJ380-installer-wine.iso"
        self.normal.write_bytes(b"normal")
        self.output.write_bytes(b"wine")

    def package(self, *, output="", mode="1", boot=True, stage=None, **extra):
        command = ["sh", ROOT / "tools/make_installer_iso.sh", stage or self.stage, self.efi, self.kernel,
                   self.root, self.payload]
        if boot:
            command.append(self.boot)
        env = dict(os.environ, INSTALLER_ISO_OUTPUT=str(output), TMPDIR=str(self.work), PYTHONDONTWRITEBYTECODE="1")
        if mode is None:
            env.pop("WINE_INSTALLER", None)
        else:
            env["WINE_INSTALLER"] = mode
        env.update(extra)
        return subprocess.run(command, cwd=self.work, capture_output=True, text=True, env=env, timeout=15)

    def reject(self, message, **options):
        result = self.package(**options)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(message, result.stderr)
        self.assertEqual((self.stage / "sentinel").read_bytes(), b"existing stage")
        self.assertEqual(self.normal.read_bytes(), b"normal")
        self.assertEqual(self.output.read_bytes(), b"wine")
        self.assertFalse(list(self.work.glob("tmp.*")))

    def packaging_tools(self):
        # Exercise the real preflight, stream index, staging and output rename.
        # Only the FAT utilities and ISO encoder are replaced.
        tools = self.work / "bin"
        tools.mkdir()
        for name in ("dd", "mkfs.vfat", "mmd", "mcopy", "xorriso"):
            tool = tools / name
            body = "exit 0"
            if name == "xorriso":
                body = '''while [ "$1" != -o ]; do shift; done
printf 'new ISO' > "$2"
exit "${ENCODER_EXIT:-0}"'''
            tool.write_text("#!/bin/sh\nset -eu\n" + body + "\n")
            tool.chmod(0o755)
        return str(tools) + os.pathsep + os.environ["PATH"]

    def test_wine_preflight_yields_normal_ext4_file_index(self):
        records = desktop()
        canonical = b"/apps/Windows/Notepad.exe"
        alias = wine.PE + b"notepad.exe"
        records[alias] = pak.Entry(alias, pak.HARDLINK, mode=0, link=canonical)
        records[b"/lib"] = pak.Entry(b"/lib", pak.DIRECTORY, mode=0o755)
        self.payload.write_bytes(pak.encode(records.values()))
        metadata = self.work / "metadata"
        wine.prepare(self.payload, self.boot, self.output, self.stage, metadata)
        crc = wine.index.CRC()
        self.addCleanup(crc.close)
        plain = self.work / "plain"
        wine.index.prepare(self.payload, plain, crc)
        self.assertEqual(metadata.read_bytes(), plain.read_bytes())
        files = self.work / "files"
        wine.index.files(metadata, self.payload, files, crc, self.boot)
        self.assertEqual(struct.unpack_from("<8sI", files.read_bytes()), (wine.index.MAGIC, 3))

    def test_damaged_or_test_only_desktop_is_refused_before_replacing_stage(self):
        for path, replacement, error in (
            (b"/usr/bin/xj380-wine", None, "missing Wine desktop file"),
            (wine.PE + b"cmd.exe", None, "missing Wine desktop file"),
            (wine.PE + b"ntdll.dll", None, "missing Wine desktop file"),
            (b"/usr/share/wine/wine.inf", None, "missing Wine desktop file"),
            (b"/etc/fonts/fonts.conf", None, "missing Wine desktop file"),
            (b"/system/licenses/x11/MANIFEST.json", None, "missing Wine desktop file"),
            (b"/usr/lib/libXrender.so.1", None, "missing Wine desktop file"),
            (b"/usr/bin/Xwayland", (pak.REGULAR, b"data"), "non-executable"),
            (b"/usr/bin/wine64", (pak.SYMLINK, b"wrong"), "command symlink"),
            (b"/apps/Windows/Notepad.exe", (pak.REGULAR, b"fake"), "does not match"),
            (b"/apps/wine-tests/hello.exe", (pak.REGULAR, b"probe"), "unexpected Wine system entry"),
        ):
            with self.subTest(path=path):
                records = desktop()
                if replacement:
                    records[path] = pak.Entry(path, *replacement)
                else:
                    del records[path]
                self.payload.write_bytes(pak.encode(records.values()))
                for mode in ("1", "complete"):
                    with self.subTest(mode=mode):
                        self.reject(error, mode=mode)

    def test_profile_and_output_must_be_explicitly_separate(self):
        self.payload.write_bytes(self.root.read_bytes())
        self.reject("must be 0, 1 or complete", mode="yes")
        for mode in ("1", "complete"):
            self.reject("requires independent boot files", mode=mode, boot=False)
            self.reject("single ext4 PAK2", mode=mode)
        alias = self.work / "alias.iso"
        os.link(self.normal, alias)
        link = self.work / "link.iso"
        link.symlink_to(self.normal)
        for path in (self.normal, alias, link):
            self.reject("choose a separate Wine installer ISO", output=path)
        self.reject("inside the ISO staging tree", output=self.stage / "wine.iso")

    def test_complete_keeps_the_dedicated_output_and_publishes_only_on_success(self):
        self.payload.write_bytes(pak.encode(desktop().values()))
        path = self.packaging_tools()
        failed = self.package(mode="complete", output=self.output, PATH=path, ENCODER_EXIT="9")
        self.assertEqual(failed.returncode, 9, failed.stderr)
        self.assertEqual(self.normal.read_bytes(), b"normal")
        self.assertEqual(self.output.read_bytes(), b"wine")
        self.assertFalse(list(self.work.glob("*.tmp.*")))
        result = self.package(mode="complete", output=self.output, PATH=path)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines()[-1], self.normal.name)
        self.assertEqual(self.normal.read_bytes(), b"new ISO")
        self.assertEqual(self.output.read_bytes(), b"wine")
        index = (self.stage / "installer/system-index.pak").read_bytes()
        self.assertEqual(struct.unpack_from("<8sI", index), (wine.index.MAGIC, 3))
        self.assertFalse(list(self.work.glob("tmp.*")))
        result = self.package(mode="1", PATH=path)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines()[-1], self.output.name)
        self.assertEqual(self.output.read_bytes(), b"new ISO")
        self.assertEqual((self.stage / "installer/system-index.pak").read_bytes(), index)

    def test_complete_rejects_unsafe_outputs_before_touching_stage(self):
        self.payload.write_bytes(pak.encode(desktop().values()))
        self.reject("inside the ISO staging tree", mode="complete", stage=self.work)
        self.reject("metadata cannot be inside", mode="complete", TMPDIR=str(self.stage))
        self.normal.unlink()
        self.normal.symlink_to(self.output)
        for link in ("symlink", "hardlink"):
            with self.subTest(link=link):
                if link == "hardlink":
                    self.normal.unlink()
                    os.link(self.output, self.normal)
                result = self.package(mode="complete")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("separate Wine installer ISO", result.stderr)
                self.assertEqual(self.output.read_bytes(), b"wine")
                self.assertTrue((self.stage / "sentinel").is_file())

    def test_complete_preflight_cannot_redirect_the_output_or_stream_metadata(self):
        self.payload.write_bytes(pak.encode(desktop().values()))
        for output, metadata, message in (
            (self.output, self.work / "index", "complete installer output must be"),
            (self.normal, self.normal, "metadata cannot replace"),
            (self.normal, self.output, "metadata cannot replace"),
        ):
            with self.subTest(output=output, metadata=metadata):
                result = subprocess.run(["python3", "-B", ROOT / "tools/check_installer_payloads.py",
                                         self.root, self.payload, "--wine", self.boot, output, self.stage,
                                         metadata, "--complete"], cwd=self.work, capture_output=True,
                                        text=True, timeout=15)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)
                self.assertEqual(self.normal.read_bytes(), b"normal")
                self.assertEqual(self.output.read_bytes(), b"wine")

    def test_generic_profiles_keep_accepting_plain_system_packages(self):
        self.payload.write_bytes(pak.encode([pak.Entry(b"/", pak.DIRECTORY, mode=0o755)]))
        path = self.packaging_tools()
        for mode in (None, "0"):
            with self.subTest(mode=mode):
                result = self.package(mode=mode, output=self.output, PATH=path)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(self.normal.read_bytes(), b"new ISO")
                self.assertEqual(self.output.read_bytes(), b"wine")

    def test_boot_files_count_towards_stream_budget(self):
        with self.payload.open("wb") as stream:
            stream.write(pak.MAGIC)
            stream.truncate((4 << 30) - 1)
        self.reject("logical source stream exceeds 4 GiB")


if __name__ == "__main__":
    unittest.main()
