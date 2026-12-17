"""Local QEMU image staging checks. These tests never boot either system."""
import json
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest.mock import patch

from tools import qemu_runtime as qemu, terminal_runtime, x11_runtime as x11


class QemuRuntimeTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.root = self.work / "guest"
        self.home = self.root / qemu.HOME

    def stage_fixture(self):
        source = self.work / "sample"
        source.write_bytes(b"private test content")
        inputs = {key: source for key in (
            qemu.HOST_BINARY.name, "lib/libsample.so.1", "OVMF.fd", *("share/" + path.name for path in qemu.DATA)
        )}
        manifest = {"schema": 1, "local_test_only": True, "packages": {"sample": {"version": "1"}},
                    "origin": {name: {"source": str(source), "package": "sample"} for name in inputs}}
        with patch.object(qemu, "inputs", return_value=(inputs, manifest)):
            return qemu.stage(self.root)

    def test_fresh_directory_and_private_loader_path(self):
        system_lib = self.root / "usr/lib/libsample.so.1"
        system_lib.parent.mkdir(parents=True)
        system_lib.write_bytes(b"original")
        manifest = self.stage_fixture()
        self.assertEqual(json.loads((self.root / qemu.MANIFEST).read_text()), manifest)
        self.assertEqual(system_lib.read_bytes(), b"original")
        with patch.object(qemu, "validate_closure", return_value={}) as closure:
            self.assertEqual(qemu.validate(self.root)["version"], "1")
            self.assertEqual(closure.call_args.args[:2], (self.root, [qemu.BINARY]))
            self.assertEqual(closure.call_args.args[2][0], "/apps/qemu/lib")
        with self.assertRaises(FileExistsError):
            self.stage_fixture()

    def test_failed_copy_does_not_publish_partial_runtime(self):
        with patch.object(qemu, "inputs", return_value=({"OVMF.fd": self.work / "missing"}, {})):
            with self.assertRaises(FileNotFoundError):
                qemu.stage(self.root)
        self.assertFalse(self.home.exists())

    def test_rejects_redirected_staging_and_validation(self):
        self.root.mkdir()
        (self.root / "apps").symlink_to(self.work)
        with self.assertRaisesRegex(ValueError, "symlink parent"):
            self.stage_fixture()
        (self.root / "apps").unlink()
        self.stage_fixture()
        (self.home / "lib").rename(self.home / "old")
        (self.home / "lib").symlink_to("old")
        with self.assertRaisesRegex(ValueError, "QEMU content mismatch"):
            qemu.validate(self.root)

    def test_integrity_includes_firmware_and_unlisted_shadow_libraries(self):
        self.stage_fixture()
        unexpected = self.home / "lib/libc.so.6"
        unexpected.write_bytes(b"unlisted")
        with self.assertRaisesRegex(ValueError, "unlisted QEMU library"):
            qemu.validate(self.root)
        unexpected.unlink()
        (self.home / "OVMF.fd").write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "QEMU content mismatch: OVMF.fd"):
            qemu.validate(self.root)

    def test_gui_requires_matching_qemu_module_builds(self):
        executable = self.work / "qemu"
        modules = tuple(self.work / path.name for path in qemu.GUI_MODULES)
        executable.write_bytes(b"qemu_stamp_0123abcd\0")
        for module in modules:
            module.write_bytes(executable.read_bytes())
        qemu.check_module_abi(executable, modules)
        modules[-1].write_bytes(b"qemu_stamp_0123abcd4567\0")
        with self.assertRaisesRegex(ValueError, "build stamp"):
            qemu.check_module_abi(executable, modules)

    def stage_terminal(self):
        lock = terminal_runtime.load_lock()
        cache = terminal_runtime.cache_path()
        archives = [cache / package["archive"] for package in lock["packages"]]
        if (not shutil.which("dpkg-query") or not terminal_runtime.zstd_tool()
                or not all(path.is_file() for path in [qemu.HOST_BINARY, *qemu.DATA, *archives])):
            self.skipTest("requires local Ubuntu QEMU and the prepared terminal package cache")
        terminal_runtime.stage(self.root, cache, lock)

    def test_installed_ubuntu_qemu_with_locked_guest_glibc(self):
        self.stage_terminal()
        guest_libc = self.root / "usr/lib/libc.so.6"
        before = terminal_runtime.digest(guest_libc)
        manifest = qemu.stage(self.root)
        result = qemu.validate(self.root)
        self.assertEqual(result["sha256"], terminal_runtime.digest(qemu.HOST_BINARY))
        self.assertGreater(result["objects"], 3)
        self.assertEqual(terminal_runtime.digest(guest_libc), before)
        self.assertTrue((self.home / "licenses/qemu-system-x86.copyright").is_file())
        self.assertTrue((self.home / "share/vgabios-stdvga.bin").is_file())
        self.assertFalse((self.home / "modules").exists())
        self.assertNotIn("lib/libSDL2-2.0.so.0", manifest["sha256"])
        with self.assertRaisesRegex(ValueError, "display profile mismatch"):
            qemu.validate(self.root, gui=True)
        for name in ("ld-linux-x86-64.so.2", "libc.so.6", "libm.so.6"):
            self.assertNotIn("lib/" + name, manifest["sha256"])
        guest_libc.unlink()
        with self.assertRaisesRegex(ValueError, "missing dependency libc.so.6"):
            qemu.validate(self.root)

    def test_sdl_module_closure_keeps_xwayland_intact(self):
        lock = x11.load_lock()
        archives = [x11.CACHE / item["archive"] for group in ("packages", "source_reviews", "standalone_notices")
                    for item in lock[group]]
        if not all(path.is_file() for path in [*qemu.GUI_MODULES, *archives]):
            self.skipTest("requires local Ubuntu QEMU SDL modules and the prepared X11 cache")
        self.stage_terminal()
        (self.root / "bin").mkdir()
        (self.root / "bin/sh").symlink_to("../usr/bin/bash")
        x11.stage(self.root, x11.CACHE, lock)
        manifest = qemu.stage(self.root, gui=True)
        self.assertEqual(qemu.validate(self.root, gui=True), qemu.validate(self.root))
        self.assertIn("lib/libSDL2-2.0.so.0", manifest["sha256"])
        self.assertEqual({path.name for path in (self.home / "modules").iterdir()}, {"ui-opengl.so", "ui-sdl.so"})
        x11.verify(self.root, x11.CACHE, lock)
        (self.home / "modules/ui-sdl.so").write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "QEMU content mismatch: modules/ui-sdl.so"):
            qemu.validate(self.root, gui=True)


if __name__ == "__main__":
    unittest.main()
