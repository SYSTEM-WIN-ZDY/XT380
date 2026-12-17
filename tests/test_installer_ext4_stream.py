# SPDX-License-Identifier: Apache-2.0
"""Indexed native ext4 import/readback: bounded source, CRCs, and first-error stop."""
from dataclasses import replace
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import tempfile
import unittest

import test_installer_ext4_import as fixtures

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"
INSTALLER = ROOT / "OpenXJ380/kernel/installer"
encoder = fixtures.encoder


class InstallerExt4StreamTests(unittest.TestCase):
    inode = fixtures.InstallerExt4ImportTests.inode
    check_linux_metadata = fixtures.InstallerExt4ImportTests.check_linux_metadata

    @classmethod
    def setUpClass(cls):
        for tool in ("clang++", "debugfs", "e2fsck"):
            if not shutil.which(tool):
                raise unittest.SkipTest(tool + " is required")
        cls.work = Path(tempfile.mkdtemp(prefix="xj380-installer-ext4-stream-"))
        include = cls.work / "include/installer"
        include.mkdir(parents=True)
        for name in ("package.h", "ext4_import.h", "ext4_verify.h", "progress.h"):
            shutil.copyfile(ROOT / "OpenXJ380/include/installer" / name, include / name)
        helper = (ROOT / "tests/installer_ext4_import_harness.cpp").read_text()
        helper = helper[:helper.index("int main(int argc, char **argv)")]
        helper = helper.replace('"../OpenXJ380/', '"' + str(ROOT / "OpenXJ380") + '/')
        (cls.work / "import_fixture.inc").write_text(helper)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        units = ("native", "journal", "write", "directory_index", "directory_hash", "mapping", "orphan",
                 "xattr", "attributes", "namespace", "format")
        cls.sources = [INSTALLER / "package.cpp", INSTALLER / "ext4_import.cpp", INSTALLER / "ext4_verify.cpp",
                       ROOT / "tests/installer_ext4_stream_harness.cpp",
                       ROOT / "tests/test_installer_ext4_stream.py"]
        cls.sources += [ROOT / "OpenXJ380/include/installer" / name
                        for name in ("package.h", "ext4_import.h", "ext4_verify.h", "progress.h")]
        cls.sources += [CORE / (name + ".cpp") for name in units]
        cls.hashes = {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest() for p in cls.sources}
        cls.binary = cls.work / "stream"
        fixtures.run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-O1", "-g",
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", include.parent, "-I", cls.work,
                     ROOT / "tests/installer_ext4_stream_harness.cpp", INSTALLER / "package.cpp",
                     INSTALLER / "ext4_import.cpp", INSTALLER / "ext4_verify.cpp",
                     *(CORE / (name + ".cpp") for name in units), "-o", cls.binary, timeout=120)
        _, entries, cls.attribute, _ = fixtures.fixture()
        cls.payload = bytes((i * 71 + 31) % 251 for i in range(300003))
        cls.entries = [replace(entry, payload=cls.payload) if entry.path == b"/dir/payload" else entry
                       for entry in entries]
        # Odd lengths exercise packed, unaligned source-buffer positions. More
        # than one batch also checks that every CRC is validated before commit.
        sizes = (1, 3, 4095, 4096, 4097, 16383, 16384, 37)
        for ordinal in range(40):
            payload = bytes((i * 17 + ordinal) % 251 for i in range(sizes[ordinal % len(sizes)]))
            cls.entries.append(encoder.Entry(f"/dir/batch-{ordinal:03d}".encode(), encoder.REGULAR,
                                             payload, mode=0o6750, uid=65538, gid=131075,
                                             seconds=1730000000 + ordinal, nanoseconds=ordinal * 19))
        cls.source = cls.work / "source.data"
        indexed = []
        # Sparse host file proves 64-bit source offsets without resident GiB.
        with cls.source.open("wb") as stream:
            stream.seek(0x100010001)
            for entry in cls.entries:
                if entry.kind == encoder.REGULAR:
                    offset = stream.tell()
                    stream.write(entry.payload)
                    descriptor = struct.pack("<QQII", offset, len(entry.payload), encoder.crc32c(entry.payload), 0)
                    indexed.append(replace(entry, payload=descriptor))
                else:
                    indexed.append(entry)
        cls.package = cls.work / "index.pak"
        cls.package.write_bytes(encoder.encode(indexed))
        cls.base, cls.image = cls.work / "fresh.img", cls.work / "imported.img"
        cls.report = {"work": str(cls.work), "source_hashes": cls.hashes, "checks": [],
                      "source_bytes": cls.source.stat().st_size, "resident_index_bytes": cls.package.stat().st_size}
        cls.command("format", cls.base)
        cls.command("import", cls.package, cls.source, cls.base, cls.image, "ok", 0)

    @classmethod
    def command(cls, *args):
        result = fixtures.run(cls.binary, *args, env=cls.environment, timeout=90)
        cls.report["checks"].append(result.stdout.decode().strip())
        return result

    @classmethod
    def tearDownClass(cls):
        current = {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest() for p in cls.sources}
        cls.report["sources_unchanged"] = cls.hashes == current
        (cls.work / "results.json").write_text(json.dumps(cls.report, indent=2) + "\n")
        print("\nIndexed native ext4 evidence:", cls.work / "results.json")
        assert cls.report["sources_unchanged"]

    def test_01_full_streamed_bytes_metadata_links_and_linux_fsck(self):
        self.command("verify", self.package, self.source, self.image, "ok", 0)
        result = fixtures.run("e2fsck", "-fn", self.image)
        self.assertIn(b"Pass 5:", result.stdout + result.stderr)
        self.check_linux_metadata(self.image)

    def test_02_import_source_first_middle_last_fault_and_crc_change(self):
        for cut in (1, 2, 3):
            with self.subTest(source_read=cut):
                self.command("import", self.package, self.source, self.base, self.work / f"fault-{cut}.img",
                             "fault", cut)
        self.command("import", self.package, self.source, self.base, self.work / "changed.img", "crc", 0)
        self.command("import", self.package, self.source, self.base, self.work / "revalidate.img", "revalidate", 0)

    def test_04_small_file_group_source_failure_and_crc_precede_target_commit(self):
        for cut in (1, 5, 16):
            with self.subTest(source_read=cut):
                self.command("import", self.package, self.source, self.base,
                             self.work / f"small-fault-{cut}.img", "fault-small", cut)
        self.command("import", self.package, self.source, self.base,
                     self.work / "small-crc.img", "crc-small", 10)

    def test_03_verify_source_first_middle_last_fault_and_independent_crc(self):
        for cut in (1, 2, 3):
            with self.subTest(source_read=cut):
                self.command("verify", self.package, self.source, self.image, "fault", cut)
        for mode in ("crc-source", "crc-target", "crc-both"):
            with self.subTest(mutation=mode):
                self.command("verify", self.package, self.source, self.image, mode, 0)


if __name__ == "__main__":
    unittest.main()
