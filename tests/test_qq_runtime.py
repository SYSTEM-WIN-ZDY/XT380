# SPDX-License-Identifier: Apache-2.0
"""Test Linux QQ packaging with small local fixtures. No download or VM required."""
import io
import json
import os
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import Mock, patch

from tools import ninja_build, qq_runtime as qq


class QQRuntimeTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="xj380-qq-test-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.lock = qq.load_lock()
        self.archive = self.root / self.lock["archive"]
        # Supply the same tar stream as dpkg-deb --fsys-tarfile.
        command = patch.object(qq.terminal, "package_command", side_effect=lambda spec, path: ["cat", str(path)])
        self.command = command.start()
        self.addCleanup(command.stop)

    def package(self, entries):
        with tarfile.open(self.archive, "w") as output:
            for name, kind, data in entries:
                entry = tarfile.TarInfo(name)
                entry.type, entry.mode, entry.size = kind, 0o6777, len(data)
                if entry.islnk() or entry.issym():
                    entry.linkname = "/tmp/outside"
                output.addfile(entry, io.BytesIO(data))
        self.lock["sha256"] = qq.terminal.digest(self.archive)

    def test_lock_restricts_sources_and_libraries(self):
        path = self.root / "lock.json"
        for key, value in (("archive", "../qq.deb"), ("url", "https://untrusted.invalid/qq.deb"),
                           ("release_image_inclusion", True), ("architecture", "arm64"),
                           ("sha256", "Z" * 64), ("packages", [])):
            with self.subTest(key=key), self.assertRaises(ValueError):
                path.write_text(json.dumps({**self.lock, key: value}))
                qq.load_lock(path)
        package = self.lock["packages"][0]
        for key, value in (("license", "GPL-2.0"), ("url", "http://untrusted.invalid/"),
                           ("libraries", {"libuuid.so.1": "../libuuid.so.1"})):
            with self.subTest(key=key), self.assertRaises(ValueError):
                packages = [{**package, key: value}, *self.lock["packages"][1:]]
                path.write_text(json.dumps({**self.lock, "packages": packages}))
                qq.load_lock(path)

    def test_download_service_cannot_redirect_to_another_package(self):
        url = self.lock["url"]
        for value in ("https://other.invalid/qq.deb", url + ".other?query", None):
            response = io.BytesIO(json.dumps({"data": {"url": value}}).encode())
            with patch.object(qq.urllib.request, "urlopen", return_value=response), self.assertRaises(ValueError):
                qq.download_url(url)
        response = io.BytesIO(json.dumps({"data": {"url": url + "?query"}}).encode())
        with patch.object(qq.urllib.request, "urlopen", return_value=response):
            self.assertEqual(qq.download_url(url), url + "?query")

    def test_cached_package_needs_no_download_service(self):
        self.package([("opt/QQ/qq", tarfile.REGTYPE, b"QQ")])
        with patch.object(qq, "CACHE", self.root), patch.object(qq, "load_lock", return_value=self.lock), \
                patch.object(qq, "download_url") as sign, patch.object(qq.terminal, "fetch") as fetch, \
                patch.object(qq.desktop, "fetch") as dependencies:
            qq.fetch()
            sign.assert_not_called()
            fetch.assert_called_once_with(self.root, self.lock)
            dependencies.assert_called_once_with()

    def test_all_checksums_verified_before_unpack(self):
        self.package([("opt/QQ/qq", tarfile.REGTYPE, b"QQ")])
        stage = self.root / "stage"
        with self.assertRaisesRegex(ValueError, "missing or corrupt libuuid1"):
            qq.prepare(stage, self.root, self.lock)
        self.archive.write_bytes(b"corrupted")
        with self.assertRaisesRegex(ValueError, "missing or corrupt linuxqq"):
            qq.prepare(stage, self.root, self.lock)
        self.command.assert_not_called()
        self.assertFalse(stage.exists())

    def test_reject_unsafe_or_unexpected_package_members(self):
        for name, kind in (("/opt/QQ/qq", tarfile.REGTYPE), ("opt/QQ/../../escape", tarfile.REGTYPE),
                           ("opt/QQ/link", tarfile.SYMTYPE), ("opt/QQ/alias", tarfile.LNKTYPE),
                           ("opt/QQ/device", tarfile.CHRTYPE), ("usr/bin/qq", tarfile.REGTYPE)):
            with self.subTest(name=name), self.assertRaises(ValueError):
                self.package([(name, kind, b"")])
                qq.unpack(self.root, self.archive)
        self.package([("opt/QQ/qq", tarfile.REGTYPE, b"QQ")])
        (self.root / "opt").symlink_to(self.root)
        with self.assertRaisesRegex(ValueError, "symlink"):
            qq.unpack(self.root, self.archive)

    def test_keep_client_bytes_and_drop_privileged_modes(self):
        item = ("./opt/QQ/qq", tarfile.REGTYPE, b"original")
        self.package([item])
        files = qq.unpack(self.root, self.archive)
        binary = self.root / "opt/QQ/qq"
        self.assertEqual(binary.stat().st_mode & 0o7777, 0o755)
        self.assertEqual(binary.read_bytes(), item[-1])
        self.assertEqual(files, {"opt/QQ/qq": qq.terminal.digest(binary)})
        self.package([item, item])
        with self.assertRaisesRegex(ValueError, "unsafe"):
            qq.unpack(self.root / "second", self.archive)

    def test_unknown_debian_tools_are_not_installed(self):
        library = self.lock["packages"][0]
        self.assertIsNone(qq.destination("./usr/bin/uuidgen", library))
        self.assertEqual(qq.destination("./usr/share/doc/libuuid1/copyright", library),
                         qq.NOTICES + "/libuuid1/copyright")
        self.assertEqual(qq.destination(library["libraries"]["libuuid.so.1"], library), "usr/lib/libuuid.so.1")

    def test_staging_rejects_a_foreign_root_before_writing(self):
        with patch.object(qq.desktop.graphics, "stage") as graphics:
            with self.assertRaisesRegex(ValueError, "isolated"):
                qq.stage_desktop(self.root)
            graphics.assert_not_called()
        self.assertFalse(list(self.root.iterdir()))

    def test_native_module_is_required_by_the_guest_closure(self):
        module = "opt/QQ/resources/app/wrapper.node"
        self.assertIn(module, qq.REQUIRED_ELF)
        self.assertTrue(qq.OPTIONAL_ELF.isdisjoint(qq.REQUIRED_ELF))
        with patch.object(qq, "prepare", return_value=({}, [module])):
            with self.assertRaisesRegex(FileNotFoundError, "wrapper.node"):
                qq.stage(self.root)
        self.assertFalse((self.root / "apps/QQ.desktop").exists())

    def test_preserve_profile_and_refuse_foreign_image(self):
        image = self.root / "qq.img"
        system = Mock()
        disk = Mock(side_effect=lambda root, path: path.write_bytes(b"disk"))
        with patch.object(qq, "stage_desktop", return_value={"elf_roots": 2}) as stage:
            qq.ensure_image(image, {"kernel": "1"}, system, disk)
            image.write_bytes(b"user profile")
            qq.ensure_image(image, {"kernel": "1"}, system, disk)
            self.assertEqual(system.call_count, 1)
            self.assertEqual(stage.call_count, 1)
            self.assertEqual(disk.call_count, 1)
            with self.assertRaisesRegex(ValueError, "QQ_IMAGE"):
                qq.ensure_image(image, {"kernel": "2"}, system, disk)
            image.with_name(image.name + ".qq.json").unlink()
            with self.assertRaisesRegex(ValueError, "unmanaged"):
                qq.ensure_image(image, {}, system, disk)
            self.assertEqual(image.read_bytes(), b"user profile")
            with self.assertRaisesRegex(ValueError, "refusing"):
                qq.ensure_image(qq.ROOT / "XJ380.img", {}, system, disk)

    def test_entry_points_and_vm(self):
        entry = (qq.RESOURCES / "QQ.desktop").read_text()
        shortcut = json.loads((qq.RESOURCES / "QQ.jlo").read_text())
        self.assertEqual(shortcut["Path"], "/apps/QQ.desktop")
        self.assertEqual(shortcut["Icon"], "/" + qq.ICON)
        self.assertIn("Icon=" + shortcut["Icon"], entry)
        self.assertIn("/opt/QQ/qq", entry)
        self.assertIn("--ozone-platform=x11", entry)
        self.assertNotIn("--no-sandbox", entry)
        with patch.dict(os.environ, {"QQ_ACCEL": "tcg", "QQ_CPUS": "3", "FIREFOX_CPUS": "2"}, clear=True):
            for mode, expected in ((None, "user,model=e1000"), ("none", "none"), ("user", "user,model=e1000")):
                if mode is not None:
                    os.environ["QQ_NETWORK"] = mode
                args = ninja_build.qq_qemu_command(self.root / "qq.img", self.root / "log")
                self.assertEqual(args[args.index("-nic") + 1], expected)
                self.assertEqual(args[args.index("-smp") + 1], "3")
            os.environ["QQ_NETWORK"] = "invalid"
            with self.assertRaisesRegex(ValueError, "QQ_NETWORK"):
                ninja_build.qq_qemu_command(self.root / "qq.img", self.root / "log")

    def test_disk_bus_changes_only_qq_transport(self):
        image = self.root / "qq.img"
        serial = self.root / "log"
        with patch.dict(os.environ, {"QQ_ACCEL": "tcg", "FIREFOX_ACCEL": "tcg"}, clear=True):
            nvme = ninja_build.qq_qemu_command(image, serial)
            self.assertIn("nvme,drive=system,serial=XJ380-DESKTOP,bootindex=0", nvme)
            self.assertIn(f"if=none,id=system,format=raw,file={image},cache=writeback", nvme)
            os.environ["QQ_DISK_BUS"] = "ahci"
            ahci = ninja_build.qq_qemu_command(image, serial)
            self.assertIn("ide-hd,bus=ahci.0,drive=system,bootindex=0", ahci)
            self.assertEqual(ahci[ahci.index("-drive") + 1], nvme[nvme.index("-drive") + 1])
            os.environ["QQ_DISK_BUS"] = "invalid"
            with self.assertRaisesRegex(ValueError, "ahci or nvme"):
                ninja_build.qq_qemu_command(image, serial)
            self.assertIn("ahci,id=ahci", ninja_build.firefox_qemu_command(image, serial))

    def test_qq_cpu_model_tracks_qemu_extensions_and_keeps_acceleration(self):
        features = ("Recognized CPUID flags:\n  aes avx avx2 avx-vnni avx512bw fma f16c\n"
                    "  sse4.2 vaes vpclmulqdq xsave\n")
        with patch.object(ninja_build.subprocess, "run", return_value=Mock(stdout=features)) as probe:
            for cpu in ("host", "max"):
                parts = ninja_build.qq_cpu_model("qemu-custom", cpu).split(",")
                self.assertEqual(parts[0], cpu)
                self.assertEqual(len(parts), len(set(parts)))
                self.assertEqual(set(parts[1:]), {f"{flag}=off" for flag in (
                    "avx", "avx2", "avx-vnni", "avx512f", "avx512bw", "f16c", "fma", "fma4", "xop",
                    "vaes", "vpclmulqdq")})
            self.assertEqual(probe.call_args.args[0], ["qemu-custom", "-cpu", "help"])

    def test_qq_cpu_fallback_and_other_desktops(self):
        with patch.dict(os.environ, {"QQ_ACCEL": "tcg", "FIREFOX_ACCEL": "tcg"}, clear=True), \
                patch.object(ninja_build.subprocess, "run", side_effect=OSError) as probe:
            args = ninja_build.qq_qemu_command(self.root / "qq.img", self.root / "log")
            model = args[args.index("-cpu") + 1].split(",")
            self.assertEqual(model[0], "max")
            self.assertIn("avx2=off", model)
            self.assertNotIn("avx-vnni=off", model)
            firefox = ninja_build.firefox_qemu_command(self.root / "ff.img", self.root / "log")
            self.assertEqual(firefox[firefox.index("-cpu") + 1], "max")
            probe.assert_called_once()


if __name__ == "__main__":
    unittest.main()
