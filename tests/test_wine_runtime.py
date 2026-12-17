# SPDX-License-Identifier: Apache-2.0
"""Exercise the optional Wine image with synthetic packages and no network, builds or VM."""
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import Mock, patch

from tools import ninja_build, wine_runtime as wine


class WineRuntimeTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="xj380-wine-test-")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.root = self.work / "stage"
        self.lock = wine.load_lock()
        self.packages = {p["name"]: p for p in self.lock["packages"]}

    def test_locked_distribution_architecture_sources_and_checksums(self):
        path = self.work / "lock.json"
        packages = self.lock["packages"]
        for key, value in (("release_image_inclusion", True), ("architecture", "i386"),
                           ("packages", packages[:-1]), ("packages", packages + packages[:1])):
            with self.subTest(key=key), self.assertRaises(ValueError):
                path.write_text(json.dumps({**self.lock, key: value}))
                wine.load_lock(path)
        for key, value in (("archive", "../wine64_10.0~repack-6_amd64.deb"), ("source", "other"),
                           ("version", "9.0"), ("format", "xbps"), ("sha256", "G" * 64),
                           ("url", "http://untrusted.example/wine64.deb")):
            with self.subTest(key=key), self.assertRaises(ValueError):
                changed = [{**p, key: value} if p["name"] == "wine64" else p for p in packages]
                path.write_text(json.dumps({**self.lock, "packages": changed}))
                wine.load_lock(path)

    @staticmethod
    def builtin(debug):
        image = bytearray(1032 if debug else 1024)
        image[:2] = b"MZ"
        image[64:81] = b"Wine builtin DLL\0"
        struct.pack_into("<I", image, 60, 128)
        struct.pack_into("<4sHH", image, 128, b"PE\0\0", 0x8664, 2 if debug else 1)
        struct.pack_into("<HHH", image, 148, 240, 0x2026 if debug else 0x2226, 0x20b)
        struct.pack_into("<8sIIII", image, 392, b".text", 512, 4096, 512, 512)
        if debug:
            struct.pack_into("<8sIIII", image, 432, b".debug_x", 8, 8192, 8, 1024)
        image[512:516] = b"code"
        return bytes(image)

    def test_strip_only_builtin_debug_data_and_preserve_runtime(self):
        original, stripped = self.builtin(True), self.builtin(False)

        def run(args, check):
            self.assertTrue(check)
            self.assertIn("--preserve-dates", args)
            self.assertEqual(Path(args[-1]).read_bytes(), original)
            Path(args[-1]).write_bytes(output)

        with patch.object(wine.subprocess, "run", side_effect=run) as command:
            for data in (b"external zlib", stripped):
                self.assertEqual(wine.compact_builtin(data, self.work), data)
            command.assert_not_called()
            output = stripped
            self.assertEqual(wine.compact_builtin(original, self.work), stripped)
            # A broken host strip must not silently change the loader's DOS
            # marker, entry point, data directories, permissions or code.
            for offset in (64, 150, 151, 152 + 16, 152 + 112, 392 + 36, 512):
                output = bytearray(stripped)
                output[offset] ^= 1
                with self.subTest(offset=offset), self.assertRaises(ValueError):
                    wine.compact_builtin(original, self.work)
            output = b""
            with self.assertRaisesRegex(ValueError, "truncated"):
                wine.compact_builtin(original, self.work)

    def test_signed_or_truncated_builtin_never_rewritten(self):
        data = bytearray(self.builtin(True))
        data[152 + 144] = 1
        with patch.object(wine.subprocess, "run") as command:
            with self.assertRaisesRegex(ValueError, "signed"):
                wine.compact_builtin(data, self.work)
            with self.assertRaisesRegex(ValueError, "truncated"):
                wine.compact_builtin(self.builtin(True)[:-1], self.work)
            command.assert_not_called()

    def package(self, name, paths=(), extra=(), elf_mode=0o6755):
        # Use a tar stream in place of dpkg-deb's stdout. The real dependency
        # walker can inspect an ELF64 header with no dynamic dependencies.
        elf = struct.pack("<16sHHI40x", b"\x7fELF\x02\x01\x01", 3, 62, 1)
        spec = self.packages[name]
        archive = self.work / spec["archive"]
        entries = [(f"usr/share/doc/{name}/copyright", tarfile.REGTYPE)]
        entries += [(path, tarfile.REGTYPE) for path in paths]
        with tarfile.open(archive, "w") as tar:
            for path, kind in [*entries, *extra]:
                entry = tarfile.TarInfo("./" + path if not path.startswith("/") else path)
                entry.type = kind
                if entry.issym() or entry.islnk():
                    entry.linkname = "../../outside"
                data = elf if path.startswith("usr/lib/") else path.encode()
                entry.mode = elf_mode if data == elf else 0o644
                entry.size = len(data) if entry.isfile() else 0
                tar.addfile(entry, io.BytesIO(data))
        spec["sha256"] = wine.terminal.digest(archive)
        return archive

    def fixtures(self):
        (self.root / "usr/bin").mkdir(parents=True)
        self.package("wine64", ("usr/lib/wine/wine64", "usr/lib/wine/wineserver64"))
        self.package("libwine", (
            "usr/lib/wine/wineserver", "usr/share/wine/wine.inf", "usr/share/wine/nls/locale.nls",
            *(wine.PE + "/" + n for n in ("kernel32.dll", "ntdll.dll", "wineboot.exe", "cmd.exe", "notepad.exe")),
            *(wine.UNIX + "/" + n for n in ("ntdll.so", "win32u.so", "winex11.so", "winepulse.so")),
            "usr/bin/unrelated",
        ), [(wine.PE + "/zlib1.dll", tarfile.SYMTYPE)])
        self.package("fonts-wine", ("usr/share/wine/fonts/test.ttf",))
        self.package("libz-mingw-w64", ("usr/x86_64-w64-mingw32/lib/zlib1.dll",))
        for name, (member, _) in wine.LIBRARIES.items():
            self.package(name, (wine.LIB + "/" + member,))

    def stage(self):
        with patch.object(wine, "load_lock", return_value=self.lock), \
                patch.object(wine.terminal, "package_command", side_effect=lambda pkg, path: ["cat", str(path)]):
            return wine.stage(self.root, self.work)

    def test_corrupt_or_linked_archive_rejected_before_first_write(self):
        self.fixtures()
        archive = self.work / self.lock["packages"][-1]["archive"]
        original = archive.rename(self.work / "original")
        archive.write_bytes(b"truncated")
        with self.assertRaisesRegex(ValueError, "corrupt"):
            self.stage()
        archive.unlink()
        archive.symlink_to(original)
        with self.assertRaisesRegex(ValueError, "corrupt"):
            self.stage()
        self.assertFalse((self.root / "usr/lib").exists())
        self.assertFalse((self.root / wine.NOTICES).exists())

    def test_reject_unsafe_members_and_duplicate_destinations(self):
        self.fixtures()
        name = "usr/lib/wine/wine64"
        for path, kind in (("/outside", tarfile.REGTYPE), ("usr/../outside", tarfile.REGTYPE),
                           ("usr\\outside", tarfile.REGTYPE), (name, tarfile.SYMTYPE),
                           (name, tarfile.LNKTYPE), (name, tarfile.CHRTYPE), (name, tarfile.REGTYPE)):
            with self.subTest(path=path, kind=kind):
                self.package("wine64", (name,) if kind == tarfile.REGTYPE else (), [(path, kind)])
                with self.assertRaisesRegex(ValueError, "unsafe|invalid Wine payload"):
                    self.stage()
        self.assertFalse((self.work / "outside").exists())

    def test_reject_root_and_redirected_staging_directories(self):
        self.fixtures()
        with self.assertRaisesRegex(ValueError, "isolated"):
            wine.stage(Path("/"), self.work)
        linked = self.work / "linked"
        linked.symlink_to(self.root)
        with self.assertRaisesRegex(ValueError, "isolated"):
            wine.stage(linked, self.work)
        (self.root / "usr/lib").symlink_to(self.work)
        with self.assertRaisesRegex(ValueError, "symlink"):
            self.stage()
        self.assertFalse((self.work / "wine").exists())

    def test_selected_payload_closure_notices_aliases_and_external_zlib(self):
        self.fixtures()
        result = self.stage()
        manifest = json.loads((self.root / wine.NOTICES / "MANIFEST.json").read_text())
        self.assertEqual(result["files"], len(manifest["files"]))
        self.assertEqual(manifest["lock"], self.lock)
        for name in self.packages:
            self.assertIn(f"{wine.NOTICES}/{name}.copyright", manifest["files"])
        for path, expected in manifest["files"].items():
            self.assertEqual(wine.terminal.digest(self.root / path), expected)
        self.assertIn("/" + wine.UNIX + "/winex11.so", manifest["closure"])
        self.assertFalse((self.root / wine.UNIX / "winepulse.so").exists())
        self.assertFalse((self.root / "usr/bin/unrelated").exists())
        self.assertEqual((self.root / wine.PE / "zlib1.dll").read_bytes(), b"usr/x86_64-w64-mingw32/lib/zlib1.dll")
        for alias, target in (("wine64", "wine64"), ("wineserver", "wineserver64")):
            path = self.root / "usr/bin" / alias
            self.assertTrue(path.is_symlink())
            self.assertTrue(path.samefile(self.root / "usr/lib/wine" / target))
            self.assertEqual(path.stat().st_mode & 0o7777, 0o755)

    def test_command_must_be_executable_and_aliases_stay_in_guest(self):
        self.fixtures()
        commands = ("usr/lib/wine/wine64", "usr/lib/wine/wineserver64")
        self.package("wine64", commands, elf_mode=0o644)
        with self.assertRaisesRegex(ValueError, "not executable"):
            self.stage()
        self.package("wine64", commands)
        (self.root / "usr/bin").rmdir()
        (self.root / "usr/bin").symlink_to(self.work)
        with self.assertRaisesRegex(ValueError, "symlink"):
            self.stage()
        self.assertFalse((self.work / "wine64").is_symlink())
        self.assertFalse((self.root / wine.NOTICES / "MANIFEST.json").exists())

    def test_incomplete_runtime_cannot_publish_manifest(self):
        self.fixtures()
        self.package("wine64", ("usr/lib/wine/wine64",))
        with self.assertRaisesRegex(ValueError, "wineserver64"):
            self.stage()
        self.assertFalse((self.root / wine.NOTICES / "MANIFEST.json").exists())

    def test_stage_system_uses_ext4_and_hashes_both_probes(self):
        probes = self.root / "apps/wine-tests"
        probes.mkdir(parents=True)
        (self.root / "system").mkdir()
        (self.root / wine.PE).mkdir(parents=True)
        (self.root / wine.PE / "notepad.exe").write_bytes(b"unchanged PE")
        for path in (self.root / "system/kernel.krl", probes / "hello.exe", probes / "wine-abi"):
            path.write_text(path.name)
        base = Mock()
        with patch.object(wine.x11, "stage"), patch.object(wine.x11, "verify") as x11_verify, \
                patch.object(wine.wine_x11, "stage", return_value={"libraries": 7}) as overlay, \
                patch.object(wine.terminal, "validate") as terminal_verify, \
                patch.object(wine, "stage", return_value={}), patch.object(wine.subprocess, "run") as run:
            report = wine.stage_system(self.root, base)
        base.assert_called_once_with(self.root, include_linux_compat=False, filesystem="ext4")
        self.assertEqual((probes / "console.sh").read_bytes(), wine.CONSOLE.read_bytes())
        self.assertEqual((self.root / "apps/Windows/Notepad.exe").read_bytes(), b"unchanged PE")
        launcher = self.root / "usr/bin/xj380-wine"
        self.assertEqual(launcher.read_bytes(), wine.GUI.read_bytes())
        self.assertTrue(launcher.stat().st_mode & 0o111)
        link = self.root / "system/resources/shortcuts/Windows.jlo"
        self.assertEqual(json.loads(link.read_text())["Path"], "/apps/Windows")
        overlay.assert_called_once_with(self.root)
        self.assertEqual(report["x11"]["libraries"], 7)
        x11_verify.assert_called_once()
        terminal_verify.assert_called_once()
        run.assert_called_once_with(
            [sys.executable, str(wine.ROOT / "tests/test_wine_abi.py"), "--build", str(probes)], check=True)
        for name in ("system/kernel.krl", "apps/wine-tests/hello.exe", "apps/wine-tests/wine-abi"):
            self.assertEqual(report["sha256"][name], wine.terminal.digest(self.root / name))

    def test_managed_disk_reuse_and_protection(self):
        image = self.work / "test.img"
        stamp = self.work / "test.img.wine.json"
        guard = self.work / "test.img.package.lock"
        components = {"kernel.krl": "a" * 64}
        with patch.object(wine, "stage_system", return_value={}) as stage, \
                patch.object(wine, "build_disk", side_effect=lambda root, path: path.write_bytes(b"disk")) as build:
            wine.ensure_image(image, components, None)
            image.write_bytes(b"user data")
            wine.ensure_image(image, components, None)
            self.assertEqual(json.loads(stamp.read_text())["components"], components)
            with self.assertRaisesRegex(ValueError, "outdated"):
                wine.ensure_image(image, {"kernel.krl": "b" * 64}, None)
            linked = self.work / "link.img"
            linked.symlink_to(image)
            with patch.object(wine, "ROOT", self.work):
                for path in (self.work / "XJ380.img", linked):
                    with self.assertRaisesRegex(ValueError, "separate"):
                        wine.ensure_image(path, components, None)
            stamp.unlink()
            with self.assertRaisesRegex(ValueError, "unmanaged"):
                wine.ensure_image(image, components, None)
            self.assertEqual(image.read_bytes(), b"user data")
            self.assertFalse(guard.exists())
            stage.assert_called_once()
            build.assert_called_once()

    def test_generated_complete_targets_include_desktop_without_test_probes(self):
        graph = self.work / "build.ninja"
        subprocess.run([sys.executable, "-B", "tools/gen_ninja.py", "--out", str(graph)], cwd=wine.ROOT, check=True)
        text = graph.read_text()
        self.assertIn("\ndefault all\n", text)
        for target in ("all:", "vdisk ", "usb.img ", "installer.root.stage "):
            line = next(line for line in text.splitlines() if line.startswith("build " + target))
            self.assertNotIn("wine", line.lower())
        for target in ("complete:", "installer.system.stage "):
            inputs = next(line.split() for line in text.splitlines() if line.startswith("build " + target))
            for name in ("tools/wine_runtime.py", "tools/wine_runtime.lock.json", "tools/wine_x11.py",
                         "tools/wine_gui.sh", "tools/wine_console.sh", "resources/linux-gui/fonts.conf",
                         "tools/x11_runtime.lock.json", "tools/x11_glx_runtime.lock.json", "out/x11.elf"):
                self.assertIn(name, inputs)
            for name in ("wine", "wine-image", "tests/wine_hello.c", "tests/wine_abi.c", "tests/test_wine_abi.py"):
                self.assertNotIn(name, inputs)
        for target in ("run-complete", "vmdk XJ380.vmdk"):
            self.assertIn(f"build {target}: python_cmd complete", text)
        for target in ("wine-fetch", "wine-image", "wine"):
            edge = text.split("build " + target + ": python_cmd", 1)[1].split("\n\n", 1)[0]
            self.assertIn("tools/wine_runtime.lock.json", edge)
            self.assertIn(f"\n  cmd = {target}\n", edge)
            if target == "wine-fetch":
                self.assertNotIn("out/kernel.krl", edge)
            else:
                self.assertIn("out/kernel.krl", edge)
                self.assertIn("tests/wine_hello.c", edge)
                self.assertIn("tests/wine_abi.c", edge)
                self.assertIn("tools/wine_console.sh", edge)
                self.assertNotIn("wine-fetch", edge)

    def test_optional_nvme_disk_preserves_cache_and_network_isolation(self):
        image = self.work / "nvme.img"
        with patch.dict(os.environ, {"WINE_DISK_BUS": "nvme", "WINE_ACCEL": "tcg"}):
            args = ninja_build.wine_qemu_command(image, self.work / "serial.log")
            self.assertIn("nvme,drive=system,serial=XJ380-DESKTOP,bootindex=0", args)
            self.assertNotIn("ahci,id=ahci", args)
            self.assertIn("cache=writeback", args[args.index("-drive") + 1])
            self.assertEqual(args[args.index("-nic") + 1], "none")
        with patch.dict(os.environ, {"WINE_DISK_BUS": "other", "WINE_ACCEL": "tcg"}):
            with self.assertRaisesRegex(ValueError, "ahci or nvme"):
                ninja_build.wine_qemu_command(image, self.work / "serial.log")

    def test_dispatch_fetch_image_and_offline_vm_separately(self):
        image = self.work / "local.img"
        env = {"WINE_IMAGE": str(image), "WINE_ACCEL": "tcg", "WINE_CPUS": "1", "WINE_DISPLAY": "none"}
        with patch.dict(os.environ, env), patch.object(ninja_build, "run") as run, \
                patch.object(ninja_build, "desktop_component_hashes", return_value={}) as components, \
                patch.object(wine, "fetch") as fetch, patch.object(wine, "ensure_image") as package:
            for command in ("wine-fetch", "wine-image", "wine"):
                with patch.object(sys, "argv", ["ninja_build.py", command]):
                    ninja_build.main()
                if command == "wine-fetch":
                    package.assert_not_called()
                else:
                    components.assert_called_with("busyterm.elf", "x11.elf", "fmanager.elf")
                    package.assert_called_with(image, {}, ninja_build.stage_full_system)
                if command != "wine":
                    run.assert_not_called()
            fetch.assert_called_once_with()
            run.assert_called_once()
            args = run.call_args.args[0]
            self.assertEqual(args[args.index("-nic") + 1], "none")
            self.assertEqual(args[args.index("-smp") + 1], "1")
            self.assertIn(f"file={image}", args[args.index("-drive") + 1])
            (self.work / "local-serial.log").symlink_to(image)
            with self.assertRaisesRegex(SystemExit, "symlink"):
                ninja_build.wine("wine")
            run.assert_called_once()


if __name__ == "__main__":
    unittest.main()
