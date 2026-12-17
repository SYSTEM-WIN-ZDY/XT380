# SPDX-License-Identifier: Apache-2.0
"""Native import -> independent read-only full manifest gate and Linux checks.

No VFS, physical lease, activation, recovery write or general fsck claim is made
by the read-only API. Actual format/import/reader sources execute under ASan and
UBSan; independent Linux mutation tools exercise clean mismatches as well.
"""
from dataclasses import replace
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest

import test_installer_ext4_import as fixtures

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"
INSTALLER = ROOT / "OpenXJ380/kernel/installer"
encoder = fixtures.encoder


def run(*arguments, **options):
    return fixtures.run(*arguments, **options)


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


class InstallerExt4VerifyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for name in ("clang++", "debugfs", "e2fsck", "nm"):
            if not shutil.which(name):
                raise unittest.SkipTest(name + " is required")
        cls.work = Path(tempfile.mkdtemp(prefix="xj380-installer-ext4-verify-"))
        cls.report = {"scope": __doc__, "work": str(cls.work), "checks": []}
        include = cls.work / "include/installer"
        include.mkdir(parents=True)
        for name in ("package.h", "ext4_import.h", "ext4_verify.h", "progress.h"):
            shutil.copyfile(ROOT / "OpenXJ380/include/installer" / name, include / name)
        fixture = (ROOT / "tests/installer_ext4_import_harness.cpp").read_text()
        fixture = fixture[:fixture.index("int main(int argc, char **argv)")]
        fixture = fixture.replace('"../OpenXJ380/', '"' + str(ROOT / "OpenXJ380") + '/')
        (cls.work / "import_fixture.inc").write_text(fixture)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        units = ("native", "journal", "write", "directory_index", "directory_hash", "mapping", "orphan",
                 "xattr", "attributes", "namespace", "format")
        cls.sources = [INSTALLER / "package.cpp", INSTALLER / "ext4_import.cpp", INSTALLER / "ext4_verify.cpp",
                       ROOT / "OpenXJ380/include/installer/ext4_verify.h",
                       ROOT / "tests/test_installer_ext4_verify.py", ROOT / "tests/installer_ext4_verify_harness.cpp"]
        cls.sources += [CORE / (name + ".cpp") for name in units]
        cls.report["source_sha256"] = {str(p.relative_to(ROOT)): digest(p) for p in cls.sources}
        cls.binary = cls.work / "verifier"
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", include.parent, "-I", cls.work,
            ROOT / "tests/installer_ext4_verify_harness.cpp", INSTALLER / "package.cpp",
            INSTALLER / "ext4_import.cpp", INSTALLER / "ext4_verify.cpp", *(CORE / (name + ".cpp") for name in units),
            "-o", cls.binary, timeout=120)
        cls.report["harness_sha256"] = digest(cls.binary)
        data, cls.entries, cls.attribute, cls.payload = fixtures.fixture()
        cls.package = cls.work / "full.pak"
        cls.package.write_bytes(data)
        cls.base = cls.work / "full32.img"
        cls.command("make", cls.package, cls.base, 32, 4)

    @classmethod
    def tearDownClass(cls):
        cls.report["final_sources"] = {str(p.relative_to(ROOT)): digest(p) for p in cls.sources}
        cls.report["sources_unchanged"] = cls.report["final_sources"] == cls.report["source_sha256"]
        (cls.work / "results.json").write_text(json.dumps(cls.report, indent=2) + "\n")
        print("\nNative manifest readback evidence:", cls.work / "results.json")
        assert cls.report["sources_unchanged"]

    @classmethod
    def command(cls, *args):
        p = run(cls.binary, *args, env=cls.environment, timeout=120)
        cls.report["checks"].append({"args": list(map(str, args)), "output": p.stdout.decode().strip()})
        return p

    def fsck(self, image):
        p = run("e2fsck", "-fn", image, timeout=90)
        self.assertIn(b"Pass 5:", p.stdout + p.stderr)
        log = self.work / (Path(image).stem + "-fsck.log")
        log.write_bytes(p.stdout + p.stderr)
        self.report.setdefault("linux_fsck", []).append({"image": str(image), "image_sha256": digest(image),
                                                       "log": str(log), "returncode": p.returncode})
        return log.read_text()

    def candidate(self, name):
        target = self.work / (name + ".img")
        shutil.copyfile(self.base, target)
        return target

    def rejected(self, target, package=None):
        before = digest(target)
        self.command("reject", package or self.package, target)
        self.assertEqual(digest(target), before)

    def test_native_profiles_full_metadata_links_symlink_cycles_and_readonly_reentry(self):
        before = digest(self.base)
        self.command("check", self.package, self.base)
        self.assertEqual(digest(self.base), before)
        self.fsck(self.base)
        self.assertEqual(run("debugfs", "-R", "cat /dir/payload", self.base).stdout, self.payload)
        other = self.work / "full129.img"
        self.command("make", self.package, other, 129, 5)
        self.fsck(other)
        package = self.work / "missing-lf.pak"
        package.write_bytes(fixtures.fixture(False)[0])
        image = self.work / "missing-lf.img"
        self.command("make", package, image, 32, 4)
        self.fsck(image)

    def test_boundaries_max_path_mapped_symlink_empty_values_and_32_attributes(self):
        E = encoder.Entry
        attributes = tuple((f"user.key-{i:02}".encode(), b"") for i in range(32))
        entries = [E(b"/", encoder.DIRECTORY, mode=0o755, xattrs=attributes)]
        path = b""
        for _ in range(15):
            path += b"/" + b"d" * 255
            entries.append(E(path, encoder.DIRECTORY, mode=0o755))
        path += b"/" + b"f" * 254
        self.assertEqual(len(path), 4095)
        entries += [E(path, encoder.REGULAR, b"long-path", mode=0o600),
                    E(b"/mapped-link", encoder.SYMLINK, b"x" * 4095, mode=0o777)]
        package = self.work / "edges.pak"
        package.write_bytes(encoder.encode(entries))
        image = self.work / "edges.img"
        self.command("make", package, image, 32, 4)
        self.fsck(image)

    def test_indexed_directory_readback_retains_exact_names(self):
        E = encoder.Entry
        entries = [E(b"/", encoder.DIRECTORY, mode=0o755)]
        entries += [E(("/file-" + f"{i:04}" + "x" * 230).encode(), encoder.REGULAR, mode=0o600)
                    for i in range(130)]
        package = self.work / "indexed.pak"
        package.write_bytes(encoder.encode(entries))
        image = self.work / "indexed.img"
        self.command("make", package, image, 32, 4)
        stat = run("debugfs", "-R", "stat /", image).stdout
        self.assertRegex(stat, rb"Flags:\s+0x81000")
        self.fsck(image)

    def test_complete_package_and_arena_preflight_refuse_without_target_io(self):
        self.command("arenas", self.package, self.base)
        root = {"path": b"/", "kind": 2, "mode": 0o755}
        bad = {"crc": self.package.read_bytes()[:-1] + bytes([self.package.read_bytes()[-1] ^ 1]),
               "legacy": b"XJPAK10\0" + bytes(8)}
        for name in (b"system.posix_acl_access", b"trusted.private", b"security.capability", b"unknown.value"):
            bad[name.decode()] = fixtures.raw_package([dict(root, attrs=fixtures.xattr(name), attr_count=1)])
        bad["symlink-ea"] = fixtures.raw_package([root, {"path": b"/symlink", "kind": 3, "mode": 0o777,
            "payload": b"self", "attrs": fixtures.xattr(b"user.bad"), "attr_count": 1}])
        bad["lostfound-regular"] = fixtures.raw_package([root, {"path": b"/lost+found", "kind": 1}])
        for name, data in bad.items():
            with self.subTest(name=name):
                package = self.work / ("bad-" + name + ".pak")
                package.write_bytes(data)
                self.command("package-reject", package, self.base)
        for name, count, component in (("long-path", 16, b"d" * 255), ("deep-path", 129, b"d")):
            path = b""
            records = [root]
            for i in range(count):
                path += b"/" + component
                records.append({"path": path, "kind": 1 if i + 1 == count else 2})
            package = self.work / (name + ".pak")
            package.write_bytes(fixtures.raw_package(records))
            self.command("wide-limits", package, self.base)

    def test_first_read_failure_is_latched_and_no_new_reads_or_retry_follow(self):
        self.command("read-faults", self.package, self.base)

    def test_expected_content_metadata_and_xattr_differences_cannot_pass(self):
        changes = [(b"/", "mode", 0o2751), (b"/dir", "uid", 1235), (b"/dir", "gid", 5679),
                   (b"/dir/payload", "nanoseconds", 999999998), (b"/dir", "seconds", 10413792001)]
        opaque = next(e for e in self.entries if e.path == b"/opaque")
        changes.append((b"/opaque", "payload", b"x" * len(opaque.payload)))
        for ordinal, (path, field, value) in enumerate(changes):
            with self.subTest(path=path, field=field):
                entries = [replace(e, **{field: value}) if e.path == path else e for e in self.entries]
                package = self.work / f"mismatch-{ordinal}.pak"
                package.write_bytes(encoder.encode(entries))
                self.rejected(self.base, package)
        payload = bytearray(self.payload); payload[777] ^= 1
        entries = [replace(e, payload=bytes(payload)) if e.path == b"/dir/payload" else e for e in self.entries]
        package = self.work / "mismatch-data.pak"; package.write_bytes(encoder.encode(entries))
        self.rejected(self.base, package)
        attributes = ((b"user.binary", b"x" * 600),)
        entries = [replace(e, xattrs=attributes) if e.path == b"/dir/payload" else e for e in self.entries]
        package = self.work / "mismatch-ea.pak"; package.write_bytes(encoder.encode(entries))
        self.rejected(self.base, package)

    def test_linux_data_namespace_attribute_and_hardlink_identity_mutations_are_refused(self):
        image = self.candidate("linux-data")
        physical = int(run("debugfs", "-R", "blocks /dir/payload", image).stdout.split()[0])
        with image.open("r+b") as stream:
            stream.seek(physical * 4096 + 777); byte = stream.read(1)
            stream.seek(-1, os.SEEK_CUR); stream.write(bytes([byte[0] ^ 1]))
        self.rejected(image)
        for name, command in [("extra-name", "ln /opaque /extra-name"),
                              ("missing-name", "unlink /self"),
                              ("extra-user-ea", "ea_set /dir/payload user.extra value"),
                              ("missing-user-ea", "ea_rm /dir/payload user.binary"),
                              ("protected-ea", "ea_set /dir/payload security.capability value")]:
            with self.subTest(name=name):
                image = self.candidate("linux-" + name)
                before = digest(image)
                run("debugfs", "-w", "-R", command, image)
                self.assertNotEqual(digest(image), before)
                self.rejected(image)
        E = encoder.Entry
        entries = [E(b"/", encoder.DIRECTORY, mode=0o755),
                   E(b"/alias-a", encoder.HARDLINK, mode=0, link=b"/file-a"),
                   E(b"/alias-b", encoder.HARDLINK, mode=0, link=b"/file-b"),
                   E(b"/file-a", encoder.REGULAR, b"same bytes", mode=0o600),
                   E(b"/file-b", encoder.REGULAR, b"same bytes", mode=0o600)]
        package = self.work / "identities.pak"; package.write_bytes(encoder.encode(entries))
        image = self.work / "identities.img"; self.command("make", package, image, 32, 4)
        for command in ("unlink /alias-a", "ln /file-b /alias-a", "unlink /alias-b", "ln /file-a /alias-b"):
            run("debugfs", "-w", "-R", command, image)
        self.fsck(image)  # Same data/metadata/link counts; only package identity groups differ.
        self.rejected(image, package)

    def test_clean_profile_journal_and_allocation_census_are_required(self):
        self.command("wrong-uuid", self.package, self.base)
        original = self.base.read_bytes()
        uuid = original[1024 + 104:1024 + 120]
        raw_crc = lambda data: encoder.crc32c(data) ^ 0xffffffff
        for name in ("recover", "orphan", "journal", "inode-bitmap", "block-bitmap", "gdt"):
            with self.subTest(name=name):
                raw = bytearray(original)
                if name in ("recover", "orphan"):
                    if name == "recover": struct.pack_into("<I", raw, 1024 + 96, 0x2c6)
                    else: struct.pack_into("<I", raw, 1024 + 232, 12)
                    struct.pack_into("<I", raw, 1024 + 1020, raw_crc(raw[1024:1024 + 1020]))
                elif name == "journal":
                    table = struct.unpack_from("<I", raw, 4096 + 8)[0]
                    inode = table * 4096 + 7 * 256
                    physical = struct.unpack_from("<I", raw, inode + 0x28 + 12 + 8)[0]
                    physical |= struct.unpack_from("<H", raw, inode + 0x28 + 12 + 6)[0] << 32
                    offset = physical * 4096
                    struct.pack_into(">I", raw, offset + 0x1c, 1)
                    struct.pack_into(">I", raw, offset + 0xfc, 0)
                    struct.pack_into(">I", raw, offset + 0xfc, raw_crc(raw[offset:offset + 1024]))
                elif name == "gdt": raw[4096 + 17] ^= 1
                else:
                    descriptor = bytearray(raw[4096:4160])
                    inode_bitmap = name == "inode-bitmap"
                    physical = struct.unpack_from("<I", descriptor, 4 if inode_bitmap else 0)[0]
                    size = 1024 if inode_bitmap else 4096
                    bitmap = bytearray(raw[physical * 4096:physical * 4096 + size])
                    free = next(i for i in range(12, size * 8) if not bitmap[i // 8] & (1 << (i % 8)))
                    bitmap[free // 8] |= 1 << (free % 8)
                    raw[physical * 4096:physical * 4096 + size] = bitmap
                    value = raw_crc(uuid + bitmap)
                    struct.pack_into("<H", descriptor, 26 if inode_bitmap else 24, value & 65535)
                    struct.pack_into("<H", descriptor, 58 if inode_bitmap else 56, value >> 16)
                    struct.pack_into("<H", descriptor, 30, 0)
                    value = raw_crc(uuid + struct.pack("<I", 0) + descriptor)
                    struct.pack_into("<H", descriptor, 30, value & 65535)
                    raw[4096:4160] = descriptor
                image = self.work / ("raw-" + name + ".img"); image.write_bytes(raw)
                self.rejected(image)


if __name__ == "__main__":
    unittest.main()
