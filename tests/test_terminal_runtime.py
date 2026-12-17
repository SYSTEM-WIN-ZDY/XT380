"""Reject host leakage, broken closures and version skew before image publication."""
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tarfile
import tempfile
import unittest
from unittest import mock
from urllib.error import HTTPError

from tools import terminal_runtime as runtime
from tools import x11_runtime
from tools.elf_runtime import Elf, GuestRoot, validate_closure

ROOT = Path(__file__).resolve().parents[1]


class PinnedMirrorTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.cache = Path(folder.name)
        self.archive = "dbus-libs-1.16.4_1.x86_64.xbps"
        self.data = b"locked package"
        self.package = {"archive": self.archive, "sha256": hashlib.sha256(self.data).hexdigest()}
        self.urls = [base + "/" + self.archive for base in runtime.VOID_REPOSITORIES]
        self.lock = {"repository": runtime.VOID_REPOSITORIES[0], "packages": [self.package]}

    def test_removed_package_is_fetched_from_a_mirror_then_reused_offline(self):
        missing = HTTPError(self.urls[0], 404, "Not Found", {}, None)
        with mock.patch.object(runtime.urllib.request, "urlopen",
                               side_effect=[missing, io.BytesIO(self.data)]) as download:
            runtime.fetch(self.cache, self.lock)
            runtime.fetch(self.cache, self.lock)
        self.assertEqual([call.args[0] for call in download.call_args_list], self.urls[:2])
        self.assertEqual((self.cache / self.archive).read_bytes(), self.data)

    def test_x11_retries_explicit_void_url_without_replacing_the_lock(self):
        self.package["url"] = self.urls[1]
        lock = {"packages": [self.package], "source_reviews": [], "standalone_notices": []}
        with mock.patch.object(runtime.urllib.request, "urlopen",
                               side_effect=[TimeoutError(), io.BytesIO(self.data)]) as download:
            x11_runtime.fetch(self.cache, lock)
        self.assertEqual([call.args[0] for call in download.call_args_list], [self.urls[1], self.urls[0]])
        self.assertEqual(self.package["url"], self.urls[1])
        self.assertEqual((self.cache / self.archive).read_bytes(), self.data)

    def test_bad_mirror_bytes_never_replace_cache(self):
        path = self.cache / self.archive
        path.write_bytes(b"old package")
        with mock.patch.object(runtime.urllib.request, "urlopen",
                               side_effect=[TimeoutError(), io.BytesIO(b"wrong version")]):
            with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                runtime.fetch(self.cache, self.lock)
        self.assertEqual(list(self.cache.iterdir()), [path])
        self.assertEqual(path.read_bytes(), b"old package")

    def test_non_void_urls_are_not_mirrored(self):
        for url in ("https://example.invalid/" + self.archive, self.urls[0] + "?signature=example",
                    self.urls[0].replace("/current/", "/current/multilib/")):
            self.assertEqual(runtime.package_urls(url, self.archive), [url])


class TerminalRuntimeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not runtime.zstd_tool():
            raise unittest.SkipTest("install zstd to test locked XBPS package staging")

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="xj380-terminal-runtime-")
        self.addCleanup(self.temporary.cleanup)
        self.work = Path(self.temporary.name)
        self.root = self.work / "image"
        self.cache = self.work / "cache"
        self.cache.mkdir()
        self.program = self.work / "bash"
        source = self.work / "main.c"
        source.write_text("int main(void) { return 0; }\n")
        subprocess.run(["cc", str(source), "-o", str(self.program)], check=True)
        libc = Path(subprocess.check_output(["cc", "-print-file-name=libc.so.6"], text=True).strip())
        loader = Path(Elf.read(self.program).interpreter)
        self.packages = {
            "glibc": {"usr/lib/libc.so.6": libc.read_bytes(),
                      "usr/lib/ld-linux-x86-64.so.2": loader.read_bytes()},
            "bash": {"usr/bin/bash": self.program.read_bytes()},
        }
        self.lock = {"schema": 1, "architecture": "x86_64", "repository": "https://example.invalid",
                     "packages": [self.package(name, files) for name, files in self.packages.items()]}

    def package(self, name, files):
        archive = self.cache / (name + ".xbps")
        content = io.BytesIO()
        with tarfile.open(fileobj=content, mode="w") as tar:
            for path, data in files.items():
                member = tarfile.TarInfo("./" + path)
                member.size, member.mode = len(data), 0o755
                tar.addfile(member, io.BytesIO(data))
        archive.write_bytes(subprocess.check_output([runtime.zstd_tool(), "-q", "-c"], input=content.getvalue()))
        return {"name": name, "version": "fixture", "archive": archive.name,
                "sha256": runtime.digest(archive)}

    def stage(self):
        runtime.stage(self.root, self.cache, self.lock)

    def test_fetch_reports_failed_archive_and_preserves_cache(self):
        package = self.lock["packages"][1]
        url = "https://example.invalid/pool/pinned-package"
        package["url"] = url
        archive = self.cache / package["archive"]
        archive.write_bytes(b"stale cache")
        before = {p.name: p.read_bytes() for p in self.cache.iterdir()}
        missing = HTTPError(url, 404, "Not Found", {}, None)
        with mock.patch.object(runtime.urllib.request, "urlopen", side_effect=missing) as download:
            with self.assertRaisesRegex(OSError, "HTTP Error 404") as caught:
                runtime.fetch(self.cache, self.lock)
        download.assert_called_once()
        self.assertEqual(download.call_args.args[0], url)
        self.assertIn(package["archive"], str(caught.exception))
        self.assertIn(url, str(caught.exception))
        self.assertEqual({p.name: p.read_bytes() for p in self.cache.iterdir()}, before)

    def test_basic_image_has_bash_and_one_coherent_runtime(self):
        self.stage()
        result = runtime.validate(self.root, self.lock)
        self.assertEqual(result["programs"], 1)
        self.assertEqual(result["objects"], 3)
        self.assertEqual((self.root / "lib64/libc.so.6").read_bytes(), self.packages["glibc"]["usr/lib/libc.so.6"])

    def test_host_overlay_is_replaced_with_locked_libraries(self):
        for name in ("lib64/libc.so.6", "lib64/ld-linux-x86-64.so.2", "lib/x86_64-linux-gnu/libc.so.6"):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"wrong host glibc")
        self.stage()
        runtime.validate(self.root, self.lock)
        self.assertEqual((self.root / "lib/x86_64-linux-gnu/libc.so.6").read_bytes(),
                         self.packages["glibc"]["usr/lib/libc.so.6"])

    def test_pinned_utf8_locale_is_installed_and_integrity_checked(self):
        locale_name = 'usr/lib/locale/C.utf8/LC_CTYPE'
        files = {**self.packages['glibc'], locale_name: b'pinned UTF-8 locale data'}
        self.lock['packages'][0] = self.package('glibc', files)
        self.stage()
        locale = self.root / locale_name
        self.assertEqual(locale.read_bytes(), files[locale_name])
        runtime.validate(self.root, self.lock)
        locale.write_bytes(b'changed locale data')
        with self.assertRaisesRegex(ValueError, 'changed after locked staging'):
            runtime.validate(self.root, self.lock)

    def test_deb_runtime_stages_matching_libraries_locale_and_notices_without_installing(self):
        if not shutil.which("dpkg-deb"):
            self.skipTest("dpkg-deb is needed for Debian package payload staging")
        packages = []
        for name, binary_name, files in (
                ("glibc", "libc6", {"usr/lib/x86_64-linux-gnu/" + Path(path).name: data
                                    for path, data in self.packages["glibc"].items()}),
                ("glibc-locale", "libc-bin", {"usr/lib/locale/C.utf8/LC_CTYPE": b"matching locale"}),
                ("glibc-gconv", "libc-gconv-modules-extra",
                 {"usr/lib/x86_64-linux-gnu/gconv/gconv-modules": b"matching encodings"})):
            # dpkg-deb checks Unix control-file modes, unavailable on some
            # /mnt/c mounts even when larger test artifacts use TMPDIR there.
            temporary = tempfile.TemporaryDirectory(prefix="xj380-terminal-deb-", dir="/tmp")
            self.addCleanup(temporary.cleanup)
            payload = Path(temporary.name)
            (payload / "DEBIAN").mkdir(parents=True)
            (payload / "DEBIAN/control").write_text(
                f"Package: {binary_name}\nVersion: 1.0\nArchitecture: amd64\n"
                "Maintainer: Test <test@example.invalid>\nDescription: runtime fixture\n")
            marker = self.work / "maintainer-script-ran"
            script = payload / "DEBIAN/postinst"
            script.write_text(f"#!/bin/sh\ntouch {marker}\n")
            script.chmod(0o755)
            files[f"usr/share/doc/{binary_name}/copyright"] = b"retained package license"
            files["usr/bin/ldconfig"] = b"not selected"
            for path, data in files.items():
                destination = payload / path
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.write_bytes(data)
            archive = self.cache / (binary_name + ".deb")
            subprocess.run(["dpkg-deb", "--build", "--root-owner-group", str(payload), str(archive)],
                           check=True, stdout=subprocess.DEVNULL)
            packages.append({"name": name, "binary_package": binary_name, "format": "deb",
                             "archive": archive.name, "sha256": runtime.digest(archive),
                             "library_directory": "usr/lib/x86_64-linux-gnu"})
        self.lock["packages"] = packages + [self.lock["packages"][1]]
        self.lock["library_search"] = ["/lib/x86_64-linux-gnu", "/usr/lib/x86_64-linux-gnu", "/lib", "/usr/lib"]
        self.stage()
        runtime.validate(self.root, self.lock)
        self.assertFalse(marker.exists())
        self.assertFalse((self.root / "usr/bin/ldconfig").exists())
        self.assertEqual((self.root / "usr/lib/locale/C.utf8/LC_CTYPE").read_bytes(), b"matching locale")
        self.assertEqual((self.root / "usr/lib/x86_64-linux-gnu/gconv/gconv-modules").read_bytes(),
                         b"matching encodings")
        for package in packages:
            notice = self.root / f"system/licenses/terminal-runtime/{package['name']}.copyright"
            self.assertEqual(notice.read_bytes(), b"retained package license")

    def test_multiarch_loader_keeps_prepared_libraries_ahead_of_host_copies(self):
        self.stage()
        directory = self.root / "usr/lib/x86_64-linux-gnu"
        directory.mkdir()
        source = self.work / "library.c"
        source.write_text("int probe(void) { return 0; }\n")
        library = self.root / "usr/lib/libprobe.so.1"
        subprocess.run(["cc", "-shared", "-fPIC", str(source), "-Wl,-soname,libprobe.so.1", "-o", str(library)],
                       check=True)
        (directory / library.name).write_bytes(b"foreign host library")
        main = self.work / "main.c"
        main.write_text("extern int probe(void); int main(void) { return probe(); }\n")
        program = self.root / "usr/bin/probe"
        subprocess.run(["cc", str(main), str(library), "-o", str(program)], check=True)
        defaults = ("/usr/lib/x86_64-linux-gnu", "/usr/lib")
        runtime.publish_host_library_aliases(self.root, defaults)
        closure = validate_closure(self.root, ["/usr/bin/probe"], defaults)
        self.assertIn("/usr/lib/libprobe.so.1", closure["/usr/bin/probe"])
        self.assertEqual((directory / library.name).read_bytes(), library.read_bytes())

    def test_musl_and_development_linker_scripts_are_preserved(self):
        for name, content in {"lib/libc.so": b"musl runtime", "usr/lib/libc.so": b"existing development script"}.items():
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(content)
        files = {**self.packages["glibc"], "usr/lib/libc.so": b"GROUP ( libc.so.6 libc_nonshared.a )"}
        self.lock["packages"][0] = self.package("glibc", files)
        self.stage()
        runtime.validate(self.root, self.lock)
        self.assertEqual((self.root / "lib/libc.so").read_bytes(), b"musl runtime")
        self.assertEqual((self.root / "usr/lib/libc.so").read_bytes(), b"existing development script")

    def test_foreign_loader_cache_is_removed_and_cannot_be_added_later(self):
        cache = self.root / "etc/ld.so.cache"
        cache.parent.mkdir(parents=True)
        cache.write_bytes(b"foreign runtime paths")
        self.stage()
        self.assertFalse(cache.exists())
        runtime.validate(self.root, self.lock)
        cache.write_bytes(b"later overlay")
        with self.assertRaisesRegex(ValueError, "ld.so.cache would override"):
            runtime.validate(self.root, self.lock)

    def test_global_preload_cannot_bypass_the_validated_closure(self):
        self.stage()
        preload = self.root / "etc/ld.so.preload"
        preload.parent.mkdir(exist_ok=True)
        preload.write_text("# comments alone do not preload a library\n")
        runtime.validate(self.root, self.lock)
        preload.write_text("/foreign/libc.so.6 # cached host interception\n")
        with self.assertRaisesRegex(ValueError, "ld.so.preload would override"):
            runtime.validate(self.root, self.lock)

    def test_overlay_symlink_cannot_redirect_runtime_writes(self):
        outside = self.work / "outside"
        outside.mkdir()
        (outside / "bashrc").write_bytes(b"preserved")
        (self.root / "etc").mkdir(parents=True)
        (self.root / "etc/bash").symlink_to(outside)
        files = {**self.packages["bash"], "etc/bash/bashrc": b"package config"}
        self.lock["packages"][1] = self.package("bash", files)
        with self.assertRaisesRegex(ValueError, "symlink parent"):
            self.stage()
        self.assertEqual((outside / "bashrc").read_bytes(), b"preserved")

    def test_non_basename_soname_cannot_create_an_external_alias(self):
        self.stage()
        outside = self.work / "outside"
        outside.mkdir()
        directory = self.root / "lib/x86_64-linux-gnu"
        directory.mkdir()
        source = self.work / "library.c"
        source.write_text("int probe(void) { return 0; }\n")
        subprocess.run(["cc", "-shared", "-fPIC", str(source), "-Wl,-soname," + str(outside / "alias.so"),
                        "-o", str(directory / "libprobe.so")], check=True)
        runtime.publish_host_library_aliases(self.root)
        self.assertFalse((outside / "alias.so").exists() or (outside / "alias.so").is_symlink())

    def test_missing_or_corrupt_archive_has_no_host_fallback(self):
        archive = self.cache / self.lock["packages"][0]["archive"]
        archive.write_bytes(b"wrong package")
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            self.stage()
        archive.unlink()
        with self.assertRaisesRegex(FileNotFoundError, "missing locked terminal package"):
            self.stage()
        self.assertFalse((self.root / "usr/bin/bash").exists())

    def test_post_staging_overwrite_and_lock_change_are_rejected(self):
        self.stage()
        (self.root / "usr/lib/libc.so.6").write_bytes(b"replaced by host or package overlay")
        with self.assertRaisesRegex(ValueError, "changed after locked staging"):
            runtime.validate(self.root, self.lock)
        other_lock = {**self.lock, "architecture": "changed"}
        with self.assertRaisesRegex(ValueError, "does not match"):
            runtime.validate(self.root, other_lock)

    def test_absolute_symlink_cannot_borrow_a_host_file(self):
        self.stage()
        alias = self.root / "lib64/ld-linux-x86-64.so.2"
        alias.unlink()
        alias.symlink_to(str(self.work / "bash"))
        with self.assertRaisesRegex(FileNotFoundError, "missing image file"):
            runtime.validate(self.root, self.lock)
        (self.root / "inside").symlink_to("/usr/bin/bash")
        self.assertEqual(GuestRoot(self.root).resolve("/inside")[0], "/usr/bin/bash")

    def test_symlink_cycle_is_bounded(self):
        self.root.mkdir()
        (self.root / "cycle").symlink_to("/cycle")
        with self.assertRaisesRegex(ValueError, "symlink cycle"):
            GuestRoot(self.root).resolve("/cycle")

    def test_dynamic_rescue_busybox_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "must be a static"):
            runtime.stage(self.root, self.cache, self.lock, busybox=self.program)

    def test_fat_flattening_preserves_all_locked_aliases(self):
        from tools import ninja_build as build
        self.stage()
        build.fix_links(self.root)
        self.assertFalse((self.root / "usr/lib64").is_symlink())
        runtime.validate(self.root, self.lock)
        (self.root / "usr/lib64/libc.so.6").write_bytes(b"wrong library in the loader's actual search directory")
        with self.assertRaisesRegex(ValueError, "changed after locked staging"):
            runtime.validate(self.root, self.lock)

    def test_unknown_interpreter_is_not_silently_skipped(self):
        self.stage()
        path = self.root / "usr/bin/broken-interpreter"
        path.write_bytes(self.program.read_bytes().replace(b"/lib64/ld-linux-x86-64.so.2", b"/bad00/ld-xxxxx-x86-64.so.2"))
        with self.assertRaisesRegex(ValueError, "unsupported image ELF interpreter"):
            runtime.validate(self.root, self.lock)

    def test_formatted_ext4_and_fat_images_retain_terminal_files(self):
        import importlib.util
        for tool in ("sgdisk", "mkfs.vfat", "mcopy", "mke2fs", "e2fsck", "debugfs"):
            if not shutil.which(tool):
                self.skipTest(f"{tool} is needed for formatted runtime readback")
        from tools import ninja_build as build
        spec = importlib.util.spec_from_file_location("terminal_image_builder", ROOT / "OpenXJ380/tools/make_disk_image.py")
        images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(images)
        for filesystem in ("ext4", "fat32"):
            self.stage()
            for name, data in {"EFI/BOOT/BOOTX64.EFI": b"MZ boot fixture",
                               "system/kernel.krl": b"kernel fixture", "system/activept.cfk": b"",
                               "config/README.md": b"configuration fixture"}.items():
                path = self.root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
            if filesystem == "fat32":
                build.fix_links(self.root)
            runtime.validate(self.root, self.lock)
            disk = self.work / (filesystem + ".img")
            with mock.patch("sys.stdout", new=io.StringIO()):
                images.build_image(self.root, disk, filesystem=filesystem)
            with disk.open("rb") as source:
                source.seek(512)
                header = source.read(512)
                source.seek(struct.unpack_from("<Q", header, 72)[0] * 512)
                entry = source.read(128)
                first, last = struct.unpack_from("<QQ", entry, 32)
                source.seek(first * 512)
                partition = self.work / "partition.img"
                if filesystem == "ext4":
                    with partition.open("wb") as target:
                        remaining = (last - first + 1) * 512
                        while remaining:
                            chunk = source.read(min(1024 * 1024, remaining))
                            self.assertTrue(chunk)
                            target.write(chunk)
                            remaining -= len(chunk)
            for name in ("usr/bin/bash", "lib64/ld-linux-x86-64.so.2", "usr/lib64/libc.so.6",
                         "system/resources/busyterm/bashrc", runtime.MANIFEST):
                if filesystem == "ext4":
                    # debugfs does not follow the final symlink like a guest
                    # open does. Check its target bytes, then read the resolved
                    # regular file from disk independently of the host copy.
                    parts = Path(name).parts
                    for count in range(1, len(parts) + 1):
                        link = self.root.joinpath(*parts[:count])
                        if link.is_symlink():
                            metadata = subprocess.check_output(
                                ["debugfs", "-R", "stat /" + "/".join(parts[:count]), str(partition)],
                                stderr=subprocess.DEVNULL)
                            self.assertIn(str(link.readlink()).encode(), metadata)
                    resolved = GuestRoot(self.root).resolve(name)[0]
                    actual = subprocess.check_output(["debugfs", "-R", "cat " + resolved, str(partition)],
                                                     stderr=subprocess.DEVNULL)
                else:
                    actual = subprocess.check_output(["mtype", "-i", f"{disk}@@{first * 512}", "::/" + name])
                self.assertEqual(actual, GuestRoot(self.root).resolve(name)[1].read_bytes(), (filesystem, name))
            # Start the next profile with ordinary base directories again.
            shutil.rmtree(self.root)

    def test_symbol_version_mismatch_is_detected_without_running_elf(self):
        self.stage()
        program = self.root / "usr/bin/version-probe"
        data = self.program.read_bytes()
        version = next(version for values in Elf(data).requires.values() for version in values
                       if version.startswith("GLIBC_"))
        replacement = "GLIBC_" + "9" * (len(version) - 6)
        program.write_bytes(data.replace(version.encode(), replacement.encode()))
        with self.assertRaisesRegex(ValueError, "lacks versions GLIBC_"):
            runtime.validate(self.root, self.lock)

    def test_missing_recursive_dependency_is_rejected(self):
        self.stage()
        name = self.root / "usr/bin/nested"
        lib = self.root / "usr/lib/libprobe.so.1"
        (self.work / "lib.c").write_text("int probe(void) { return 0; }")
        (self.work / "nested.c").write_text("extern int probe(void); int main(void) { return probe(); }")
        subprocess.run(["cc", "-shared", "-fPIC", str(self.work / "lib.c"), "-Wl,-soname,libprobe.so.1",
                        "-o", str(lib)], check=True)
        subprocess.run(["cc", str(self.work / "nested.c"), str(lib), "-o", str(name)], check=True)
        runtime.validate(self.root, self.lock)
        lib.unlink()
        with self.assertRaisesRegex(ValueError, "missing dependency libprobe.so.1"):
            runtime.validate(self.root, self.lock)

    def test_malformed_elf_range_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "range exceeds"):
            Elf(self.program.read_bytes()[:64])
        self.stage()
        (self.root / "usr/bin/truncated").write_bytes(self.program.read_bytes()[:20])
        with self.assertRaisesRegex(ValueError, "truncated ELF header"):
            runtime.validate(self.root, self.lock)

    def test_validation_precedes_image_publication(self):
        from tools import ninja_build as build
        previous = self.work / "system.img"
        previous.write_bytes(b"previous valid image")
        with mock.patch.object(build, "stage_full_system", side_effect=ValueError("bad runtime")), \
             mock.patch.object(build, "reset_dir"), \
             mock.patch.object(build, "run") as formatter:
            with self.assertRaisesRegex(ValueError, "bad runtime"):
                build.vdisk(complete=False, image_path=previous)
            formatter.assert_not_called()
        self.assertEqual(previous.read_bytes(), b"previous valid image")

    def test_required_checks_run_after_optional_overlay_and_fat_flattening(self):
        from tools import ninja_build as build
        events = []
        ignored = ("stage_base", "cp", "copy_system_apps", "copy_common_assets", "copy_modules",
                   "cp_glob", "copy_stardust_examples", "run")
        from contextlib import ExitStack
        with ExitStack() as stack:
            for name in ignored:
                stack.enter_context(mock.patch.object(build, name))
            for name in ("stage_linux_compat", "stage_terminal_runtime", "stage_native_environment",
                         "fix_links", "verify_terminal_runtime"):
                stack.enter_context(mock.patch.object(build, name, side_effect=lambda *_, n=name: events.append(n)))
            build.stage_full_system(self.root, include_linux_compat=True, filesystem="fat32")
        self.assertEqual(events, ["stage_linux_compat", "stage_terminal_runtime", "stage_native_environment",
                                  "fix_links", "verify_terminal_runtime"])

    def test_standalone_compat_command_cannot_bypass_runtime_validation(self):
        from tools import ninja_build as build
        from contextlib import ExitStack
        events = []
        with ExitStack() as stack:
            stack.enter_context(mock.patch("sys.argv", ["ninja_build.py", "stage-linux-compat"]))
            stack.enter_context(mock.patch.dict(os.environ, {"VDISK_ROOT": str(self.root)}))
            for name in ("stage_linux_compat", "stage_terminal_runtime", "verify_terminal_runtime"):
                stack.enter_context(mock.patch.object(build, name, side_effect=lambda *_, n=name: events.append(n)))
            build.main()
        self.assertEqual(events, ["stage_linux_compat", "stage_terminal_runtime", "verify_terminal_runtime"])


if __name__ == "__main__":
    unittest.main()
