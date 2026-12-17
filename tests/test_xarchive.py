"""Exercise the real CLI, codecs, filesystem safety and GUI on the host."""

import io
import json
import hashlib
import resource
import signal
import os
from pathlib import Path
import random
import re
import shutil
import struct
import subprocess
import tarfile
import tempfile
import unittest
import zipfile
import zlib
from native_text_test_support import prepare_native_text_headers

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "user/xarchive"
ENV = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}


class XArchiveTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.compiler = shutil.which("g++")
        if not cls.compiler:
            raise unittest.SkipTest("A host C++ compiler is required")
        cls.build = tempfile.TemporaryDirectory(prefix="xj380-xarchive-build-")
        cls.addClassCleanup(cls.build.cleanup)
        cls.binary = Path(cls.build.name) / "xarchive"
        support = Path(cls.build.name)
        (support / "xi18n.h").write_text(
            '#pragma once\nextern "C" const char *xapi_Translate(int, const char *, const char *);\n')
        (support / "xj380_i18n.h").write_text(
            '#pragma once\n#include <xi18n.h>\n#define XJ380_LANGUAGE_EN_US 1\n'
            'inline int xj380_read_language() { return 0; }\n'
            '#define XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS 1000\n'
            '#define XJ380_MOUSE_DOUBLE_CLICK_MIN_MS 100\n'
            '#define XJ380_MOUSE_DOUBLE_CLICK_MAX_MS 2000\n'
            'inline uint64_t xj380_read_setting_number(const char *, uint64_t fallback) { return fallback; }\n')
        english = json.loads((ROOT / "translations/en_US/xarchive.json").read_text())
        entries = "\n".join(
            "    if (!strcmp(key, %s)) return %s;" % (json.dumps(key), json.dumps(value, ensure_ascii=False))
            for key, value in english.items())
        cls.i18n_stub = support / "i18n_stub.cpp"
        cls.i18n_stub.write_text(
            '#include <cstring>\nextern "C" const char *xapi_Translate(int language, const char *key, '
            'const char *fallback) {\n    if (language == 1) {\n' + entries +
            '\n    }\n    return fallback;\n}\n')
        cls.flags = ["-std=c++11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                     "-I", str(support)]
        subprocess.run([cls.compiler, *cls.flags, str(ROOT / "tests/xarchive_host_harness.cpp"),
                        *[str(APP / name) for name in ("archive.cpp", "deflate.cpp", "cli.cpp")],
                        str(cls.i18n_stub), "-o", str(cls.binary)], check=True, timeout=120)

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="xj380-xarchive-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.payload = b"XJ380 archive interoperability test\n" * 2048 + bytes(range(256)) * 32

    def run_cli(self, *args, ok=True, cwd=None):
        result = subprocess.run([str(self.binary), *map(str, args)], cwd=cwd or self.root,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                timeout=45, env=ENV)
        if ok:
            self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout.decode(errors="replace"))
        return result

    def tree(self):
        nested = self.root / "src/nested"
        nested.mkdir(parents=True)
        (nested / "empty folder").mkdir()
        (nested / "repeated.bin").write_bytes(self.payload)
        (nested / "empty.txt").write_bytes(b"")
        (nested / "中文 文件.txt").write_bytes("星际压缩测试".encode())
        (nested / "random.bin").write_bytes(random.Random(380).randbytes(32768))
        return self.root / "src"

    def compare_tree(self, left, right):
        files = [p.relative_to(left) for p in left.rglob("*") if p.is_file()]
        self.assertEqual(set(files), {p.relative_to(right) for p in right.rglob("*") if p.is_file()})
        for path in files:
            self.assertEqual((left / path).read_bytes(), (right / path).read_bytes())
        self.assertTrue((right / "nested/empty folder").is_dir())

    def test_zip_and_tar_recursive_round_trip(self):
        source = self.tree()
        for kind in ("zip", "tar"):
            with self.subTest(kind=kind):
                archive = self.root / f"created.{kind}"
                self.run_cli("-c", archive, "./src/")
                if kind == "zip":
                    with zipfile.ZipFile(archive) as opened:
                        self.assertIsNone(opened.testzip())
                        item = opened.getinfo("src/nested/repeated.bin")
                        self.assertEqual(item.compress_type, zipfile.ZIP_DEFLATED)
                        self.assertLess(item.compress_size, item.file_size)
                        self.assertEqual(opened.read(item), self.payload)
                        chinese = opened.getinfo("src/nested/中文 文件.txt")
                        self.assertTrue(chinese.flag_bits & 0x800)
                else:
                    with tarfile.open(archive, "r:") as opened:
                        self.assertEqual(opened.extractfile("src/nested/repeated.bin").read(), self.payload)
                listed = self.run_cli("-l", archive).stdout.decode()
                self.assertIn("src/nested/中文 文件.txt", listed)
                self.run_cli("-t", archive)
                target = self.root / f"{kind} output"
                self.run_cli("-x", archive, "-C", target)
                self.compare_tree(source, target / "src")

    def test_external_zip_store_and_deflate_levels(self):
        for compression, level in [(zipfile.ZIP_STORED, None), *[(zipfile.ZIP_DEFLATED, n) for n in (0, 1, 6, 9)]]:
            archive = self.root / f"external-{compression}-{level}.zip"
            with zipfile.ZipFile(archive, "w", compression=compression, compresslevel=level) as opened:
                opened.comment = b"Comment containing an incomplete PK\x05\x06 signature"
                opened.writestr("nested/", b"")
                opened.writestr("nested/hello world.txt", self.payload)
                opened.writestr("nested/empty", b"")
            target = self.root / f"out-{compression}-{level}"
            self.run_cli("test", archive)
            self.run_cli("extract", archive, "--directory", target)
            self.assertEqual((target / "nested/hello world.txt").read_bytes(), self.payload)
            self.assertEqual((target / "nested/empty").read_bytes(), b"")

    def test_zip_data_descriptors_from_nonseekable_writer(self):
        class Nonseekable(io.BytesIO):
            def seek(self, *args):
                raise OSError("not seekable")
        buffer = Nonseekable()
        with zipfile.ZipFile(buffer, "w", zipfile.ZIP_DEFLATED) as opened:
            opened.writestr("data", self.payload)
        archive = self.root / "descriptor.zip"
        archive.write_bytes(buffer.getvalue())
        self.assertTrue(struct.unpack_from("<H", archive.read_bytes(), 6)[0] & 8)
        self.run_cli("-t", archive)
        self.run_cli("-x", archive, "-C", "out")
        self.assertEqual((self.root / "out/data").read_bytes(), self.payload)

    def test_classic_cp437_and_invalid_utf8_names(self):
        archive = self.root / "legacy.zip"
        data = bytearray(self.raw_zip("cafe.txt", b"hello", b"hello", method=0))
        central = data.index(b"PK\x01\x02")
        for flags in (6, central + 8):
            struct.pack_into("<H", data, flags, 0)
        data[33] = data[central + 49] = 0x82  # CP437 e acute.
        archive.write_bytes(data)
        self.assertIn("café.txt", self.run_cli("-l", archive).stdout.decode())
        self.run_cli("-x", archive, "-C", "legacy-out")
        self.assertEqual((self.root / "legacy-out/café.txt").read_bytes(), b"hello")
        for flags in (6, central + 8):
            struct.pack_into("<H", data, flags, 0x800)
        archive.write_bytes(data)
        self.run_cli("-t", archive, ok=False)

    def raw_zip(self, name, payload, compressed, method=8):
        name = name.encode()
        crc = zlib.crc32(payload)
        local = struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, 0x800, method, 0, 0x21,
                            crc, len(compressed), len(payload), len(name), 0) + name + compressed
        central = struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 20, 20, 0x800, method, 0, 0x21,
                              crc, len(compressed), len(payload), len(name), 0, 0, 0, 0, 0, 0) + name
        end = struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, 1, 1, len(central), len(local), 0)
        return local + central + end

    def test_raw_deflate_fixed_dynamic_multiblock_and_random_inputs(self):
        rng = random.Random(380)
        for i in range(30):
            payload = self.payload if i < 3 else rng.randbytes(i * 937) if i & 1 else bytes([i]) * (i * 1231)
            strategy = (zlib.Z_FIXED, zlib.Z_DEFAULT_STRATEGY, zlib.Z_HUFFMAN_ONLY)[i % 3]
            encoder = zlib.compressobj(6, zlib.DEFLATED, -15, strategy=strategy)
            midpoint = len(payload) // 2
            compressed = encoder.compress(payload[:midpoint]) + encoder.flush(zlib.Z_SYNC_FLUSH)
            compressed += encoder.compress(payload[midpoint:]) + encoder.flush()
            archive = self.root / f"raw-{i}.zip"
            archive.write_bytes(self.raw_zip("data", payload, compressed))
            self.run_cli("-t", archive)
            self.run_cli("-x", archive, "-C", f"out-{i}")
            self.assertEqual((self.root / f"out-{i}/data").read_bytes(), payload)
            source = self.root / f"input-{i}"
            source.write_bytes(payload)
            made = self.root / f"made-{i}.zip"
            self.run_cli("-c", made, source)
            with zipfile.ZipFile(made) as opened:
                self.assertEqual(opened.read(source.name), payload)

    def test_empty_archives(self):
        archive = self.root / "empty.zip"
        with zipfile.ZipFile(archive, "w"):
            pass
        for archive in (archive, self.root / "empty.tar"):
            if archive.suffix == ".tar":
                archive.write_bytes(bytes(1024))
            self.run_cli("-t", archive)
            self.assertIn(b"0 entries", self.run_cli("-l", archive).stdout)
            self.run_cli("-x", archive, "-C", archive.stem + archive.suffix + "-out")

    def test_tar_pax_gnu_long_names_and_global_metadata(self):
        name = "目录/" + "说明" * 40 + ".txt"
        for kind in (tarfile.USTAR_FORMAT, tarfile.PAX_FORMAT, tarfile.GNU_FORMAT):
            archive = self.root / f"external-{kind}.tar"
            kwargs = {"pax_headers": {"comment": "XJ380 test"}} if kind == tarfile.PAX_FORMAT else {}
            with tarfile.open(archive, "w", format=kind, **kwargs) as opened:
                member = tarfile.TarInfo(name if kind != tarfile.USTAR_FORMAT else "nested/data")
                member.size = len(self.payload)
                member.mtime = 1234.5 if kind == tarfile.PAX_FORMAT else 1234
                opened.addfile(member, io.BytesIO(self.payload))
            self.run_cli("-t", archive)
            target = self.root / f"tar-{kind}"
            self.run_cli("-x", archive, "-C", target)
            output = name if kind != tarfile.USTAR_FORMAT else "nested/data"
            self.assertEqual((target / output).read_bytes(), self.payload)
            listed = self.run_cli("-l", archive).stdout.decode()
            self.assertIn(output, listed)
            self.assertIn("1 entries", listed)

    def test_created_tar_pax_preserves_long_utf8_paths(self):
        source = self.root / ("说明" * 40 + ".txt")
        source.write_bytes(self.payload)
        self.run_cli("-c", "long.tar", source)
        with tarfile.open(self.root / "long.tar", "r:") as opened:
            self.assertEqual(opened.getnames(), [source.name])
            self.assertEqual(opened.extractfile(source.name).read(), self.payload)
        self.run_cli("-x", "long.tar", "-C", "long-out")
        self.assertEqual((self.root / "long-out" / source.name).read_bytes(), self.payload)

    def test_archive_inside_source_is_excluded_with_relative_paths(self):
        self.tree()
        for kind in ("zip", "tar"):
            self.run_cli("-c", f"src/self.{kind}", "src/.")
            if kind == "zip":
                with zipfile.ZipFile(self.root / f"src/self.{kind}") as opened:
                    self.assertNotIn(f"src/self.{kind}", opened.namelist())
            else:
                with tarfile.open(self.root / f"src/self.{kind}", "r:") as opened:
                    self.assertNotIn(f"src/self.{kind}", opened.getnames())

    def test_current_directory_input_and_multiple_sources(self):
        source = self.tree()
        self.run_cli("-c", "../cwd.zip", ".", cwd=source)
        with zipfile.ZipFile(self.root / "cwd.zip") as opened:
            self.assertIn("src/nested/repeated.bin", opened.namelist())
        (self.root / "one").write_bytes(b"one")
        (self.root / "two").write_bytes(b"two")
        self.run_cli("a", "both.zip", "one", "two")
        with zipfile.ZipFile(self.root / "both.zip") as opened:
            self.assertEqual(opened.namelist(), ["one", "two"])

    def test_creation_never_truncates_existing_output_or_input(self):
        for kind in ("zip", "tar"):
            path = self.root / f"existing.{kind}"
            path.write_bytes(self.payload)
            self.run_cli("-c", path, path, ok=False)
            self.assertEqual(path.read_bytes(), self.payload)
            self.run_cli("-c", path, "missing-input", ok=False)
            self.assertEqual(path.read_bytes(), self.payload)
            self.run_cli("-c", f"failed.{kind}", "missing-input", ok=False)
            self.assertFalse((self.root / f"failed.{kind}").exists())

    def test_duplicate_roots_and_source_links_are_rejected(self):
        for parent in ("a", "b"):
            (self.root / parent).mkdir()
            (self.root / parent / "same").write_bytes(self.payload)
        (self.root / "link").symlink_to("a/same")
        os.mkfifo(self.root / "pipe")
        for kind in ("zip", "tar"):
            for inputs in (("a/same", "b/same"), ("link",), ("pipe",)):
                self.run_cli("-c", f"bad.{kind}", *inputs, ok=False)
                self.assertFalse((self.root / f"bad.{kind}").exists())

    def make_archive(self, kind, name="data", data=b"new data", type=None):
        path = self.root / f"sample.{kind}"
        if kind == "zip":
            with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as opened:
                if type is not None:
                    member = zipfile.ZipInfo(name)
                    member.create_system = 3
                    member.external_attr = type << 16
                    opened.writestr(member, data)
                else:
                    opened.writestr(name, data)
        else:
            with tarfile.open(path, "w", format=tarfile.USTAR_FORMAT) as opened:
                member = tarfile.TarInfo(name)
                if type is not None:
                    member.type = type
                    member.linkname = "../outside"
                    opened.addfile(member)
                else:
                    member.size = len(data)
                    opened.addfile(member, io.BytesIO(data))
        return path

    def test_extraction_preserves_existing_files_and_refuses_symlink_parents(self):
        outside = self.root / "outside"
        outside.mkdir()
        for kind in ("zip", "tar"):
            target = self.root / f"target-{kind}"
            target.mkdir()
            (target / "data").write_bytes(b"keep this file")
            archive = self.make_archive(kind)
            self.run_cli("-x", archive, "-C", target, ok=False)
            self.assertEqual((target / "data").read_bytes(), b"keep this file")
            (target / "link").symlink_to(outside, target_is_directory=True)
            archive = self.make_archive(kind, "link/escape")
            self.run_cli("-x", archive, "-C", target, ok=False)
            self.assertFalse((outside / "escape").exists())
            archive = self.make_archive(kind, "final-link")
            (target / "final-link").symlink_to(outside / "escape")
            self.run_cli("-x", archive, "-C", target, ok=False)
            self.assertFalse((outside / "escape").exists())

    def test_path_traversal_absolute_and_windows_paths_are_rejected(self):
        for kind in ("zip", "tar"):
            for name in ("../escape", "a/../../escape", "/escape", "C:/escape", "a\\escape", "a:stream",
                         ".. /escape", "a/.../escape", "a./escape", "a /escape"):
                with self.subTest(kind=kind, name=name):
                    archive = self.make_archive(kind, name)
                    self.run_cli("-t", archive, ok=False)
                    self.run_cli("-x", archive, "-C", "safe-root", ok=False)
                    self.assertFalse((self.root / "escape").exists())
                    self.assertEqual(list((self.root / "safe-root").rglob("*")), [])

    def test_links_devices_unsupported_compression_and_encryption_are_rejected(self):
        for type in (tarfile.SYMTYPE, tarfile.LNKTYPE, tarfile.FIFOTYPE, tarfile.CHRTYPE, tarfile.GNUTYPE_SPARSE):
            archive = self.make_archive("tar", "link", type=type)
            self.run_cli("-t", archive, ok=False)
        archive = self.make_archive("zip", "link", type=0o120777)
        self.run_cli("-t", archive, ok=False)
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_BZIP2) as opened:
            opened.writestr("data", self.payload)
        self.run_cli("-t", archive, ok=False)
        archive = self.make_archive("zip")
        data = bytearray(archive.read_bytes())
        central = data.index(b"PK\x01\x02")
        data[6] |= 1
        data[central + 8] |= 1
        archive.write_bytes(data)
        self.run_cli("-t", archive, ok=False)

    def test_crc_failure_and_mismatched_headers_do_not_publish_a_file(self):
        archive = self.root / "corrupt.zip"
        data = self.raw_zip("data", b"original", b"originaX", method=0)
        archive.write_bytes(data)
        self.run_cli("-t", archive, ok=False)
        self.run_cli("-x", archive, "-C", "crc-out", ok=False)
        self.assertFalse((self.root / "crc-out/data").exists())
        archive = self.make_archive("zip")
        original = archive.read_bytes()
        for offset, value in [(30, ord("X")), (8, 0), (6, 1)]:
            data = bytearray(original)
            data[offset] = value
            archive.write_bytes(data)
            self.run_cli("-t", archive, ok=False)
        data = bytearray(original)
        central = data.index(b"PK\x01\x02")
        data[central + 46 + 1] = 0
        archive.write_bytes(data)
        self.run_cli("-l", archive, ok=False)

    def test_truncated_tar_bad_checksum_and_malformed_pax_fail(self):
        archive = self.make_archive("tar")
        original = archive.read_bytes()
        for malformed in (original[:100], original[:513], original[:1024], bytes(512),
                          bytes([original[0] ^ 1]) + original[1:]):
            archive.write_bytes(malformed)
            self.run_cli("-t", archive, ok=False)
        for record in (b"999 path=escape\n", b"18 path=../escape\n", b"0 x=1\n", b"17 GNU.sparse=1\n"):
            stream = io.BytesIO()
            with tarfile.open(fileobj=stream, mode="w", format=tarfile.USTAR_FORMAT) as opened:
                header = tarfile.TarInfo("PaxHeaders/data")
                header.type = tarfile.XHDTYPE
                header.size = len(record)
                opened.addfile(header, io.BytesIO(record))
                member = tarfile.TarInfo("data")
                opened.addfile(member)
            archive.write_bytes(stream.getvalue())
            self.run_cli("-t", archive, ok=False)

    def test_malformed_deflate_and_mismatched_64_bit_lengths(self):
        archive = self.root / "bad.zip"
        for compressed in (b"\x07", b"\x03", b"\0\1\0\0\0X", b"\x03\0garbage"):
            archive.write_bytes(self.raw_zip("data", b"", compressed))
            self.run_cli("-t", archive, ok=False)
        data = bytearray(self.raw_zip("data", b"", b"\x03\0"))
        central = data.index(b"PK\x01\x02")
        struct.pack_into("<I", data, central + 24, 64 * 1024 * 1024 + 1)
        archive.write_bytes(data)
        self.run_cli("-t", archive, ok=False)

    def test_zip_and_tar_stream_files_above_the_previous_64_mib_limit(self):
        source = self.root / "large.bin"
        with source.open("wb") as output:
            output.truncate(65 * 1024 * 1024)
        for kind in ("zip", "tar"):
            self.run_cli("-c", f"large.{kind}", source)
            self.run_cli("-t", f"large.{kind}")
            self.run_cli("-x", f"large.{kind}", "-C", f"large-{kind}-out")
            result = self.root / f"large-{kind}-out/large.bin"
            self.assertEqual(result.stat().st_size, source.stat().st_size)
            with result.open("rb") as opened:
                while block := opened.read(1024 * 1024):
                    self.assertEqual(block, bytes(len(block)))

    def test_python_force_zip64_seekable_and_streamed_descriptors(self):
        class Nonseekable(io.BytesIO):
            def seek(self, *args):
                raise OSError("not seekable")
        for streaming in (False, True):
            buffer = Nonseekable() if streaming else io.BytesIO()
            with zipfile.ZipFile(buffer, "w", compression=zipfile.ZIP_DEFLATED) as opened:
                with opened.open("nested/large.txt", "w", force_zip64=True) as output:
                    output.write(self.payload * 4)
            path = self.root / f"python-zip64-{streaming}.zip"
            path.write_bytes(buffer.getvalue())
            self.run_cli("-t", path)
            self.assertIn(b"nested/large.txt", self.run_cli("-l", path).stdout)
            self.run_cli("-x", path, "-C", f"zip64-{streaming}-out")
            self.assertEqual((self.root / f"zip64-{streaming}-out/nested/large.txt").read_bytes(), self.payload * 4)

    def test_stream_callbacks_and_zip64_writer_offsets(self):
        binary = self.root / "stream-test"
        subprocess.run([self.compiler, *self.flags, str(ROOT / "tests/xarchive_stream_harness.cpp"),
                        str(APP / "deflate.cpp"), str(self.i18n_stub), "-o", str(binary)], check=True, timeout=120)
        subprocess.run([str(binary), str(self.root)], check=True, timeout=45, env=ENV)
        plain = (self.root / "plain.bin").read_bytes()
        self.assertEqual(zlib.decompress((self.root / "coded.deflate").read_bytes(), -15), plain)
        path = self.root / "writer-offset.zip"
        with zipfile.ZipFile(path) as opened:
            self.assertEqual(opened.read("data.bin"), plain)
            self.assertTrue(opened.getinfo("empty/").is_dir())
            self.assertGreater(opened.getinfo("data.bin").header_offset, 1 << 32)
        self.run_cli("-x", path, "-C", "writer-out")
        self.assertEqual((self.root / "writer-out/data.bin").read_bytes(), plain)
        self.assertTrue((self.root / "writer-out/empty").is_dir())

    def zip64_fixture(self, *, raw_size=None, compressed_size=None, offset=0, descriptor=False,
                      signature=True, omit_extra=False, end64=True, central_offset_only=False):
        payload = self.payload
        encoder = zlib.compressobj(6, zlib.DEFLATED, -15)
        compressed = encoder.compress(payload) + encoder.flush()
        raw_size = len(payload) if raw_size is None else raw_size
        compressed_size = len(compressed) if compressed_size is None else compressed_size
        name = b"data.txt"
        crc = zlib.crc32(payload)
        flags = 0x800 | (8 if descriptor else 0)
        local_extra = struct.pack("<HHQQ", 1, 16, 0 if descriptor else raw_size,
                                  0 if descriptor else compressed_size)
        if omit_extra:
            local_extra = b""
        local = struct.pack("<IHHHHHIIIHH", 0x04034B50, 45, flags, 8, 0, 0x21,
                            0 if descriptor else crc, 0xFFFFFFFF, 0xFFFFFFFF, len(name), len(local_extra))
        local += name + local_extra + compressed
        if descriptor:
            local += (b"PK\x07\x08" if signature else b"") + struct.pack("<IQQ", crc, compressed_size, raw_size)
        extra_values = [offset] if central_offset_only else [raw_size, compressed_size, offset]
        extra = struct.pack("<HH", 1, 8 * len(extra_values)) + struct.pack("<" + "Q" * len(extra_values), *extra_values)
        central = struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 45, 45, flags, 8, 0, 0x21, crc,
                              compressed_size if central_offset_only else 0xFFFFFFFF,
                              raw_size if central_offset_only else 0xFFFFFFFF,
                              len(name), len(extra), 0, 0, 0, 0, 0xFFFFFFFF) + name + extra
        central_offset = offset + len(local)
        trailer = b""
        if end64:
            trailer = struct.pack("<IQHHIIQQQQ", 0x06064B50, 44, 45, 45, 0, 0, 1, 1, len(central), central_offset)
            trailer += struct.pack("<IIQI", 0x07064B50, 0, central_offset + len(central), 1)
        end = struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, 0xFFFF if end64 else 1, 0xFFFF if end64 else 1,
                          0xFFFFFFFF if end64 else len(central), 0xFFFFFFFF if end64 else central_offset, 0)
        return local, central + trailer + end

    def test_zip64_eocd_extra_fields_and_optional_descriptor_signatures(self):
        for descriptor in (False, True):
            for signature in (False, True):
                for central_offset_only in (False, True):
                    path = self.root / "fixture.zip"
                    local, tail = self.zip64_fixture(descriptor=descriptor, signature=signature,
                                                    central_offset_only=central_offset_only)
                    path.write_bytes(local + tail)
                    with zipfile.ZipFile(path) as opened:
                        self.assertEqual(opened.read("data.txt"), self.payload)
                    self.run_cli("-t", path)
                    target = self.root / f"out-{descriptor}-{signature}-{central_offset_only}"
                    self.run_cli("-x", path, "-C", target)
                    self.assertEqual((target / "data.txt").read_bytes(), self.payload)

    def test_zip64_offsets_above_four_gib_with_sparse_archive(self):
        path = self.root / "offset.zip"
        offset = (1 << 32) + 123
        local, tail = self.zip64_fixture(offset=offset, central_offset_only=True)
        with path.open("wb") as output:
            output.write(b"PK\x03\x04")
            output.seek(offset)
            output.write(local + tail)
        with zipfile.ZipFile(path) as opened:
            self.assertEqual(opened.read("data.txt"), self.payload)
            self.assertGreater(opened.getinfo("data.txt").header_offset, 1 << 32)
        self.run_cli("-l", path)
        self.run_cli("-t", path)
        self.run_cli("-x", path, "-C", "offset-out")
        self.assertEqual((self.root / "offset-out/data.txt").read_bytes(), self.payload)

    def test_zip64_invalid_lengths_locators_disks_and_overflow_are_rejected(self):
        path = self.root / "bad64.zip"
        local, tail = self.zip64_fixture()
        original = bytearray(local + tail)
        central = original.index(b"PK\x01\x02")
        eocd64 = original.index(b"PK\x06\x06")
        locator = original.index(b"PK\x06\x07")
        for offset, fmt, value in [(locator + 8, "Q", (1 << 64) - 1),
                                   (locator + 16, "I", 2), (eocd64 + 4, "Q", (1 << 64) - 1),
                                   (eocd64 + 32, "Q", 1 << 32), (eocd64 + 40, "Q", (1 << 64) - 1),
                                   (eocd64 + 48, "Q", (1 << 64) - 1),
                                   (central + 46 + 8 + 4, "Q", (1 << 64) - 1),
                                   (central + 46 + 8 + 4 + 8, "Q", (1 << 64) - 1),
                                   (central + 46 + 8 + 4 + 16, "Q", (1 << 64) - 1)]:
            malformed = bytearray(original)
            struct.pack_into("<" + fmt, malformed, offset, value)
            path.write_bytes(malformed)
            self.run_cli("-t", path, ok=False)
        for kwargs in ({"omit_extra": True}, {"raw_size": (1 << 32) + 1},
                       {"compressed_size": (1 << 32) + 1}):
            local, tail = self.zip64_fixture(**kwargs)
            path.write_bytes(local + tail)
            self.run_cli("-x", path, "-C", "bad-out", ok=False)
            self.assertFalse((self.root / "bad-out/data.txt").exists())
        # Missing ZIP64 locator, truncated TLV and a valid stream with a lying descriptor.
        malformed = original[:locator] + original[locator + 20:]
        path.write_bytes(malformed)
        self.run_cli("-t", path, ok=False)
        local, tail = self.zip64_fixture(descriptor=True)
        malformed = bytearray(local + tail)
        marker = malformed.index(b"PK\x07\x08")
        struct.pack_into("<Q", malformed, marker + 16, len(self.payload) + 1)
        path.write_bytes(malformed)
        self.run_cli("-x", path, "-C", "descriptor-out", ok=False)
        self.assertFalse((self.root / "descriptor-out/data.txt").exists())

    def test_streaming_failure_removes_partial_files_and_archives(self):
        payload = self.payload * 20
        archive = self.root / "bad-crc.zip"
        archive.write_bytes(self.raw_zip("data", payload, payload[:-1] + bytes([payload[-1] ^ 1]), method=0))
        self.run_cli("-x", archive, "-C", "crc-out", ok=False)
        self.assertFalse((self.root / "crc-out/data").exists())
        archive = self.make_archive("zip", "data", payload)
        def limit_output():
            resource.setrlimit(resource.RLIMIT_FSIZE, (32768, 32768))
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        result = subprocess.run([str(self.binary), "-x", str(archive), "-C", "full-out"], cwd=self.root,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=ENV, preexec_fn=limit_output)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.root / "full-out/data").exists())
        source = self.root / "random.bin"
        source.write_bytes(random.Random(380).randbytes(1024 * 1024))
        result = subprocess.run([str(self.binary), "-c", "full.zip", str(source)], cwd=self.root,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=ENV, preexec_fn=limit_output)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.root / "full.zip").exists())

    @unittest.skipUnless(os.environ.get("XARCHIVE_LARGE_TESTS") == "1", "Set XARCHIVE_LARGE_TESTS=1 for the 4 GiB test")
    def test_zip64_large_round_trip_with_64_mib_address_space(self):
        binary = self.root / "xarchive-bounded"
        subprocess.run([self.compiler, "-std=c++11", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-fno-pie", "-no-pie", "-I", self.build.name, str(ROOT / "tests/xarchive_host_harness.cpp"),
                        *[str(APP / name) for name in ("archive.cpp", "deflate.cpp", "cli.cpp")],
                        str(self.i18n_stub), "-o", str(binary)], check=True, timeout=120)
        def bounded_memory():
            resource.setrlimit(resource.RLIMIT_AS, (64 * 1024 * 1024, 64 * 1024 * 1024))
        def run(*args):
            result = subprocess.run([str(binary), *map(str, args)], cwd=self.root, timeout=300,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, preexec_fn=bounded_memory)
            self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        source = self.root / "huge.bin"
        size = (1 << 32) + 65539
        with source.open("wb") as output:
            output.truncate(size)
            for offset in (0, (1 << 32) - 33, size - 32):
                output.seek(offset)
                output.write(b"XJ380 ZIP64 boundary check!" * 1)
        run("-c", "huge.zip", source)
        run("-t", "huge.zip")
        run("-x", "huge.zip", "-C", "huge-out")
        def digest(stream):
            result = hashlib.sha256()
            while chunk := stream.read(1024 * 1024):
                result.update(chunk)
            return result.digest()
        with source.open("rb") as stream:
            expected = digest(stream)
        result = self.root / "huge-out/huge.bin"
        self.assertEqual(result.stat().st_size, size)
        with result.open("rb") as stream:
            self.assertEqual(digest(stream), expected)
        with zipfile.ZipFile(self.root / "huge.zip") as opened:
            info = opened.getinfo("huge.bin")
            self.assertEqual(info.file_size, size)
            self.assertEqual(info.extract_version, 45)
            with opened.open(info) as stream:
                self.assertEqual(digest(stream), expected)
        # Python produces a separate dynamic-Huffman ZIP64 stream. Verify it
        # through the same bounded-memory reader without materializing it in RAM.
        with zipfile.ZipFile(self.root / "external64.zip", "w", zipfile.ZIP_DEFLATED, compresslevel=1) as opened:
            with opened.open("external.bin", "w", force_zip64=True) as target, source.open("rb") as stream:
                while chunk := stream.read(1024 * 1024):
                    target.write(chunk)
        run("-t", "external64.zip")

    def test_cli_aliases_and_invalid_argument_exit_status(self):
        self.assertIn(b"Usage:", self.run_cli("--help").stdout)
        for args in [(), ("-x",), ("--unknown", "x"), ("-c", "wrong.ext", "data"),
                     ("-l", "a.zip", "extra"), ("-x", "a.zip", "-C"), ("-t", "a.zip", "extra")]:
            self.assertEqual(self.run_cli(*args, ok=False).returncode, 2)
        (self.root / "data").write_bytes(self.payload)
        self.run_cli("create", "alias.ZIP", "data")
        self.run_cli("t", "alias.ZIP")
        self.run_cli("l", "alias.ZIP")
        self.run_cli("x", "alias.ZIP", "-C", "alias out")
        self.assertEqual((self.root / "alias out/data").read_bytes(), self.payload)

    def test_gui_navigation_selection_dialogs_rendering_and_input_queue(self):
        tmp = self.root
        prepare_native_text_headers(tmp)
        (tmp / "file_access.h").write_bytes((ROOT / "user/xapi/include/file_access.h").read_bytes())
        (tmp / "xpointer.h").write_bytes((ROOT / "user/xapi/include/xpointer.h").read_bytes())
        messages = (ROOT / "user/xapi/include/libsys.h").read_text()
        gui = (ROOT / "user/xapi/include/xguiapi.h").read_text()
        keys = gui[gui.index("enum XAPI_SPECIAL_KEY"):gui.index("// 4-5")]
        (tmp / "x3api.h").write_text(r'''
#pragma once
#include <cstdint>
#include "file_access.h"
#include "xpointer.h"
extern "C" int xj380_ensure_file_access(const char *, uint64_t);
using UINT32 = uint32_t;
using UINT64 = uint64_t;
using INT64 = int64_t;
using HDLE = uint64_t;
#include "native_text_host_api.h"
using MsgPrcor = void (*)(UINT64, UINT64, UINT64);
struct XWINDOW { UINT32 width, height; char *title; unsigned char sets; };
#define XWIN_NORMAL 0
#define XWIN_SUPPORT_RESIZEABLE 0x80
#define XAPI_FILE_DIALOG_OPEN 0
#define XAPI_FILE_DIALOG_SAVE 1
#define XAPI_TEXT_INPUT_BOX_BUFFER_SIZE 256
void xapi_CreateWindow(HDLE *, XWINDOW *);
void xapi_CloseWindow(HDLE);
void xapi_SetIcon(HDLE, char *);
void SetMsgPrcor(HDLE, MsgPrcor);
int SetTimedMsgPrcor(HDLE, MsgPrcor);
void xapi_DrawText(HDLE, UINT32, UINT32, char *, UINT32, UINT32);
void xapi_DrawRect(HDLE, UINT32, UINT32, UINT32, UINT32, UINT32, bool);
UINT64 xapi_CalcTextWidth(char *, UINT32);
void xapi_RefreshWindow(HDLE);
void xapi_Sleep(UINT64);
UINT64 xapi_GetTimeNano();
UINT64 xapi_FileDialog(UINT64, char *, char *, char *, UINT64);
UINT64 xapi_PutTextInputBox(HDLE, UINT64, UINT64, UINT64, char *);
void xapi_GetTextInputBox(UINT64, char *);
void xapi_DeleteTextInputBox(UINT64);
''' + "\n".join(re.findall(r"^#define\s+MSG_\w+\s+\d+.*$", messages, re.M)) + "\n" + keys)
        (tmp / "xtuiapi.h").write_text('#pragma once\n#include "x3api.h"\n')
        binary = tmp / "gui-test"
        subprocess.run([self.compiler, *self.flags, "-pthread", "-I", str(tmp),
                        "-I", str(ROOT / "user/include"),
                        str(ROOT / "tests/xarchive_gui_harness.cpp"),
                        *[str(APP / name) for name in ("archive.cpp", "deflate.cpp", "cli.cpp")],
                        str(self.i18n_stub), "-o", str(binary)], check=True, timeout=120)
        subprocess.run([str(binary), str(tmp)], check=True, timeout=45, env=ENV)


if __name__ == "__main__":
    unittest.main()
