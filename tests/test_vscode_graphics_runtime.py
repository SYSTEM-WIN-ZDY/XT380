# SPDX-License-Identifier: Apache-2.0
"""Exercise reviewed graphics data, license retention and locked ELF staging."""
import copy
import ctypes.util
import hashlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

from tools import vscode_graphics_runtime as runtime
from tools.elf_runtime import Elf


def checksum(data):
    return hashlib.sha256(data).hexdigest()


class UdevArtifactTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="xj380-udev-artifact-")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.reviews = self.work / "reviews"
        self.reviews.mkdir()
        self.library = b"reviewed libudev binary fixture"
        self.binary = self.work / "resources/vscode-acceptance/libudev.so.1"
        self.binary.parent.mkdir(parents=True)
        self.binary.write_bytes(self.library)
        self.license = b"ISC fixture license\n"
        source = b"/* reviewed source fixture */\n"
        self.archive = self.reviews / "libudev-source.tar"
        with tarfile.open(self.archive, "w") as archive:
            for name, data in (("udev.c", source), ("Makefile", b"all:\n"), ("LICENSE", self.license)):
                member = tarfile.TarInfo("libudev-zero/" + name)
                member.size = len(data)
                archive.addfile(member, io.BytesIO(data))
        self.source = {
            "archive": self.archive.name, "sha256": checksum(self.archive.read_bytes()),
            "source_files": [{"path": "udev.c", "sha256": checksum(source)}],
            "binary_sha256": checksum(self.library),
        }
        patch = mock.patch.object(runtime, "ROOT", self.work)
        patch.start()
        self.addCleanup(patch.stop)
        self.compiler = mock.patch.object(runtime.subprocess, "run",
                                          side_effect=AssertionError("host compiler must not run"))
        self.compiler.start()
        self.addCleanup(self.compiler.stop)

    def build(self):
        return runtime.build_udev(self.reviews, self.source, binary_file=self.binary)

    def test_uses_reviewed_bytes_and_license_without_host_compilation(self):
        library, legal = self.build()
        self.assertEqual(library, self.library)
        self.assertEqual(legal, {"libudev-zero/LICENSE": self.license})

    def test_modified_binary_is_rejected_with_expected_and_actual_hashes(self):
        self.binary.write_bytes(b"different host build")
        with self.assertRaisesRegex(ValueError, "runtime binary differs") as raised:
            self.build()
        self.assertIn(self.source["binary_sha256"], str(raised.exception))
        self.assertIn(checksum(self.binary.read_bytes()), str(raised.exception))

    def test_missing_binary_cannot_fall_back_to_host_compilation(self):
        self.binary.unlink()
        with self.assertRaisesRegex(ValueError, "missing reviewed.*runtime binary"):
            self.build()

    def test_bundled_binary_still_requires_the_reviewed_source_archive(self):
        self.archive.write_bytes(b"changed source archive")
        with self.assertRaisesRegex(ValueError, "missing or damaged reviewed.*source"):
            self.build()

    def test_bundled_binary_still_requires_the_reviewed_source_files(self):
        self.source["source_files"][0]["sha256"] = "0" * 64
        with self.assertRaisesRegex(ValueError, "reviewed.*source changed"):
            self.build()

    def test_binary_symlink_is_rejected(self):
        foreign = self.work / "foreign-libudev.so.1"
        foreign.write_bytes(self.library)
        self.binary.unlink()
        self.binary.symlink_to(foreign)
        with self.assertRaisesRegex(ValueError, "missing reviewed.*runtime binary"):
            self.build()

    def test_other_profiles_retain_their_source_build_and_binary_lock(self):
        other_library = b"another profile's compiled output"
        self.source["binary_sha256"] = checksum(other_library)
        self.source["build"] = {"compiler": "clang", "cflags": "-O2", "ldflags": "",
                                "version_script": "LIBUDEV_183 { global: udev_*; local: *; };\n"}

        def compile_library(command, *, check):
            self.assertTrue(check)
            self.assertEqual(command[0], "make")
            (Path(command[2]) / "libudev.so.1").write_bytes(other_library)

        with mock.patch.object(runtime.subprocess, "run", side_effect=compile_library) as compiler:
            library, _ = runtime.build_udev(self.reviews, self.source)
        compiler.assert_called_once()
        self.assertEqual(library, other_library)

    def test_repository_artifact_matches_the_existing_locked_elf_identity(self):
        root = Path(__file__).resolve().parents[1]
        source = runtime.load_lock(root / "tools/vscode_graphics_runtime.lock.json")["source_library"]
        data = (root / runtime.UDEV_BINARY).read_bytes()
        self.assertEqual(checksum(data), source["binary_sha256"])
        binary = Elf(data)
        self.assertEqual(binary.soname, "libudev.so.1")
        self.assertEqual(binary.needed, ["libc.so.6"])
        self.assertIn("LIBUDEV_183", binary.provides)
        license_data = (root / runtime.UDEV_BINARY).with_name("LICENSE").read_bytes()
        self.assertIn(b"ISC License", license_data)
        self.assertIn(b"Copyright (c) 2020-2021 illiliti", license_data)


class GraphicsRuntimeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not runtime.zstd_tool():
            raise unittest.SkipTest("zstd is required for XBPS staging tests")
        cls.compiler_work = tempfile.TemporaryDirectory(prefix="xj380-graphics-elf-")
        cls.addClassCleanup(cls.compiler_work.cleanup)
        work = Path(cls.compiler_work.name)
        source = work / "fixture.c"
        source.write_text("int graphics_fixture(void) { return 1; }\n")
        cls.binaries = {}
        for name in ("libfixture.so.1", "libudev.so.1"):
            target = work / name
            subprocess.run(["cc", "-shared", "-fPIC", "-nostdlib", "-Wl,--build-id=none",
                            "-Wl,-soname," + name, str(source), "-o", str(target)], check=True)
            cls.binaries[name] = target.read_bytes()

    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="xj380-graphics-runtime-")
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        self.root, self.cache, self.reviews = (self.work / name for name in ("root", "cache", "reviews"))
        self.cache.mkdir()
        self.reviews.mkdir()
        self.resources = self.work / "sources"
        (self.resources / "resources/linux-gui").mkdir(parents=True)
        (self.resources / "resources/licenses/terminal-runtime").mkdir(parents=True)
        (self.resources / "resources/licenses/terminal-runtime/LGPL-2.1").write_bytes(b"retained LGPL text")
        config = b"<?xml version='1.0'?><fontconfig/>\n"
        (self.resources / "resources/linux-gui/fonts.conf").write_bytes(config)
        notice = b"Separate five-condition permissive data license\n"
        (self.reviews / "data-license.txt").write_bytes(notice)
        self.data_path = "usr/share/xkeyboard-config-2/symbols/us"
        self.entries = [("./usr/lib/libfixture.so.1", self.binaries["libfixture.so.1"]),
                        ("./" + self.data_path, b"// unchanged selected US keymap\n"),
                        ("./usr/share/licenses/xkeyboard-config/COPYING", b"Retained upstream COPYING\n"),
                        ("./props.plist", b"<plist/>"),
                        ("./usr/share/xkeyboard-config-2/symbols/ir", b"excluded GPL data"),
                        ("./usr/bin/xkbcomp", b"excluded executable")]
        binary = Elf(self.binaries["libfixture.so.1"])
        self.lock = {
            "schema": 1, "usage": "local-compatibility-acceptance", "release_image_inclusion": False,
            "packages": [], "libraries": {"libfixture.so.1": {
                "package": "xkeyboard-config", "member": "./usr/lib/libfixture.so.1",
                "sha256": checksum(self.binaries["libfixture.so.1"]), "needed": binary.needed}},
            "source_library": {"archive": "reviewed-source.tar.gz", "sha256": "a" * 64,
                               "binary_sha256": checksum(self.binaries["libudev.so.1"])},
            "source_reviews": [],
            "data_files": {self.data_path: {"package": "xkeyboard-config", "member": "./" + self.data_path,
                                             "sha256": checksum(self.entries[1][1])}},
            "configuration_files": [{"source": "resources/linux-gui/fonts.conf",
                "destination": "etc/fonts/fonts.conf", "sha256": checksum(config)}],
            "standalone_notices": [{"archive": "data-license.txt", "sha256": checksum(notice),
                                     "destination": "xkeyboard-config/data-license.txt"}],
            "package_notices": {"xkeyboard-config/COPYING": {"package": "xkeyboard-config",
                "member": self.entries[2][0], "sha256": checksum(self.entries[2][1])}}
        }
        self.package(self.entries)
        patch = mock.patch.object(runtime, "ROOT", self.resources)
        patch.start()
        self.addCleanup(patch.stop)
        patch = mock.patch.object(runtime, "build_udev", return_value=(self.binaries["libudev.so.1"],
                                                                 {"libudev-zero/LICENSE": b"ISC fixture license"}))
        patch.start()
        self.addCleanup(patch.stop)

    def package(self, entries):
        content = io.BytesIO()
        with tarfile.open(fileobj=content, mode="w") as archive:
            for name, data in entries:
                member = tarfile.TarInfo(name)
                if isinstance(data, tuple):
                    member.type, member.linkname = tarfile.SYMTYPE, data[0]
                    archive.addfile(member)
                else:
                    member.size = len(data)
                    archive.addfile(member, io.BytesIO(data))
        destination = self.cache / "xkeyboard-config-fixture.xbps"
        destination.write_bytes(subprocess.check_output([runtime.zstd_tool(), "-q", "-c"], input=content.getvalue()))
        self.lock["packages"] = [{"name": "xkeyboard-config", "archive": destination.name,
                                  "sha256": runtime.digest(destination),
                                  "license_choice": "MIT AND LicenseRef-Programmer-Dvorak"}]

    def stage(self):
        return runtime.stage(self.root, self.cache, self.reviews, self.lock)

    def test_selected_data_notices_config_and_real_elf_closure(self):
        lock_path = self.work / "lock.json"
        lock_path.write_text(json.dumps(self.lock))
        self.assertEqual(runtime.load_lock(lock_path), self.lock)
        staged = self.stage()
        result = runtime.validate(self.root, self.lock)
        self.assertEqual(staged["data_files"], 1)
        self.assertEqual(result["objects"], 2)
        self.assertFalse(result["guest_execution_verified"])
        self.assertFalse((self.root / "usr/bin/xkbcomp").exists())
        self.assertFalse((self.root / "usr/share/xkeyboard-config-2/symbols/ir").exists())
        for path in (self.data_path, "etc/fonts/fonts.conf", runtime.LEGAL + "/xkeyboard-config/COPYING",
                     runtime.LEGAL + "/xkeyboard-config/data-license.txt"):
            self.assertTrue((self.root / path).is_file(), path)

    def test_locked_required_files_cannot_be_removed_or_rehashed_in_manifest(self):
        self.stage()
        manifest_path = self.root / runtime.MANIFEST
        original = json.loads(manifest_path.read_text())
        for path in (self.data_path, "etc/fonts/fonts.conf", "usr/lib/libfixture.so.1", "usr/lib/libudev.so.1",
                     runtime.LEGAL + "/xkeyboard-config/COPYING", runtime.LEGAL + "/xkeyboard-config/data-license.txt"):
            with self.subTest(path=path):
                manifest = copy.deepcopy(original)
                del manifest["files"]["/" + path]
                manifest_path.write_text(json.dumps(manifest))
                with self.assertRaisesRegex(ValueError, "required locked"):
                    runtime.validate(self.root, self.lock)
                target = self.root / path
                data = target.read_bytes()
                target.write_bytes(b"changed input")
                manifest = copy.deepcopy(original)
                manifest["files"]["/" + path] = checksum(target.read_bytes())
                manifest_path.write_text(json.dumps(manifest))
                with self.assertRaisesRegex(ValueError, "required locked"):
                    runtime.validate(self.root, self.lock)
                target.write_bytes(data)
        manifest_path.write_text(json.dumps(original))
        runtime.validate(self.root, self.lock)

    def test_missing_changed_duplicate_or_symlink_selected_data_is_rejected(self):
        cases = [self.entries[:1] + self.entries[2:],
                 [*self.entries, self.entries[1]],
                 [self.entries[0], (self.entries[1][0], b"changed data"), *self.entries[2:]],
                 [self.entries[0], (self.entries[1][0], ("/tmp/foreign",)), *self.entries[2:]]]
        for entries in cases:
            with self.subTest(entries=entries):
                self.package(entries)
                with self.assertRaisesRegex(ValueError, "selected|omits"):
                    self.stage()

    def test_required_license_inputs_cannot_be_missing_or_modified(self):
        for entries in (self.entries[:2] + self.entries[3:],
                        [*self.entries[:2], (self.entries[2][0], b"changed COPYING"), *self.entries[3:]]):
            with self.subTest(entries=entries):
                self.package(entries)
                with self.assertRaisesRegex(ValueError, "license notice"):
                    self.stage()
        self.package(self.entries)
        (self.reviews / "data-license.txt").write_bytes(b"changed standalone license")
        with self.assertRaisesRegex(ValueError, "standalone license"):
            self.stage()

    def test_archive_traversal_and_config_tampering_cannot_escape_root(self):
        for path in ("../outside", "/tmp/outside", "usr/share/../../outside", "usr\\share\\outside"):
            self.package([*self.entries, (path, b"bad")])
            with self.assertRaisesRegex(ValueError, "unsafe"):
                self.stage()
        self.assertFalse((self.work / "outside").exists())
        self.package(self.entries)
        (self.resources / "resources/linux-gui/fonts.conf").write_bytes(b"modified configuration")
        with self.assertRaisesRegex(ValueError, "configuration changed"):
            self.stage()

    def test_local_only_scope_cannot_be_relabelled_as_release_or_native_linkage(self):
        self.stage()
        path = self.root / runtime.MANIFEST
        original = json.loads(path.read_text())
        for key in ("native_os_linkage", "release_image_inclusion"):
            manifest = copy.deepcopy(original)
            manifest[key] = True
            path.write_text(json.dumps(manifest))
            with self.assertRaisesRegex(ValueError, "manifest"):
                runtime.validate(self.root, self.lock)

    def test_original_png_mime_data_with_real_gio_and_pixbuf(self):
        if not ctypes.util.find_library("gio-2.0") or not ctypes.util.find_library("gdk_pixbuf-2.0"):
            self.skipTest("host GIO and GdkPixbuf are required for stream decoding")
        sources = Path(__file__).resolve().parents[1] / "resources/linux-gui"
        # A separate process avoids GIO's cached global MIME state. In-memory
        # decoding also excludes a filename-extension fallback.
        subprocess.run([sys.executable, "-c", r'''
import ctypes as c, ctypes.util, os, pathlib, struct, sys, zlib
os.environ['XDG_DATA_HOME'] = sys.argv[1]
os.environ['XDG_DATA_DIRS'] = sys.argv[1]
gio = c.CDLL(ctypes.util.find_library('gio-2.0'))
pixbuf = c.CDLL(ctypes.util.find_library('gdk_pixbuf-2.0'))
gio.g_content_type_guess.argtypes = (c.c_char_p, c.c_void_p, c.c_size_t, c.POINTER(c.c_int))
gio.g_content_type_guess.restype = c.c_char_p
gio.g_memory_input_stream_new_from_data.argtypes = (c.c_void_p, c.c_ssize_t, c.c_void_p)
gio.g_memory_input_stream_new_from_data.restype = c.c_void_p
pixbuf.gdk_pixbuf_new_from_stream.argtypes = (c.c_void_p, c.c_void_p, c.POINTER(c.c_void_p))
pixbuf.gdk_pixbuf_new_from_stream.restype = c.c_void_p
pixbuf.gdk_pixbuf_get_width.argtypes = (c.c_void_p,)
pixbuf.gdk_pixbuf_get_height.argtypes = (c.c_void_p,)
def chunk(kind, data):
    return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
png = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>2I5B', 1, 1, 8, 2, 0, 0, 0)) +
       chunk(b'IDAT', zlib.compress(b'\x00\x7f\x20\x40')) + chunk(b'IEND', b''))
uncertain, error = c.c_int(), c.c_void_p()
assert gio.g_content_type_guess(None, png, len(png), c.byref(uncertain)) == b'image/png'
assert not uncertain.value
stream = gio.g_memory_input_stream_new_from_data(png, len(png), None)
image = pixbuf.gdk_pixbuf_new_from_stream(stream, None, c.byref(error))
assert image and not error.value, 'PNG stream decoder failed with isolated MIME data'
assert pixbuf.gdk_pixbuf_get_width(image) == pixbuf.gdk_pixbuf_get_height(image) == 1
''', str(sources)], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
