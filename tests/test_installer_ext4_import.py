# SPDX-License-Identifier: Apache-2.0
"""Actual native formatter -> bounded PAK2 importer -> Linux recovery oracles.

The importer owns no target acquisition/publication policy. These host tests
give it exclusive immutable images and package storage; no VFS/installer boot,
physical-device lease, authentication or all-or-nothing installation is claimed.
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"
INSTALLER = ROOT / "OpenXJ380/kernel/installer"
spec = importlib.util.spec_from_file_location("ext4_import_encoder", ROOT / "tools/make_pak.py")
encoder = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = encoder
spec.loader.exec_module(encoder)


def run(*arguments, accepted=(0,), **options):
    result = subprocess.run(list(map(str, arguments)), capture_output=True, **options)
    if result.returncode not in accepted:
        raise AssertionError(f"{arguments}: {result.returncode}\n"
                             f"{result.stdout.decode(errors='replace')}\n{result.stderr.decode(errors='replace')}")
    return result


def xattr(name, value=b""):
    return struct.pack("<HHI", len(name), 0, len(value)) + name + value


def raw_package(entries):
    """Wire fixtures independent of encoder policy, including rejected input."""
    body = bytearray()
    for ordinal, entry in enumerate(entries, 1):
        path, payload, attrs = entry["path"], entry.get("payload", b""), entry.get("attrs", b"")
        body += struct.pack("<QIHHQQIIIIqII", 64 + len(path) + len(payload) + len(attrs), len(path),
                            entry.get("kind", 1), entry.get("attr_count", 0), entry.get("id", ordinal),
                            len(payload), entry.get("mode", 0o644), entry.get("uid", 123),
                            entry.get("gid", 456), entry.get("nsec", 17), entry.get("sec", 1730000000),
                            len(attrs), 0)
        body += path + payload + attrs
    count = sum(entry.get("kind", 1) != 4 for entry in entries)
    data = sum(len(entry.get("payload", b"")) for entry in entries if entry.get("kind", 1) == 1)
    header = struct.pack("<8sIIQQQQIII", encoder.MAGIC, 2, 64, len(body) + 64, len(entries), count,
                         data, 0, 0, encoder.crc32c(body))
    return header + struct.pack("<I", encoder.crc32c(header)) + body


def fixture(include_lost_found=True):
    E = encoder.Entry
    binary = bytes((ordinal * 113 + 255) & 255 for ordinal in range(600))
    payload = bytes((ordinal * 71 + 31) % 251 for ordinal in range(120003))
    entries = [
        E(b"/", encoder.DIRECTORY, mode=0o2750, uid=65538, gid=131075,
          seconds=-1, nanoseconds=123456789, xattrs=((b"user.root", binary),)),
        E(b"/a-forward", encoder.HARDLINK, mode=0, link=b"/dir/payload"),
        E(b"/b-symlink-alias", encoder.HARDLINK, mode=0, link=b"/opaque"),
        E(b"/cycle-a", encoder.SYMLINK, b"cycle-b", mode=0o777, seconds=1730000002),
        E(b"/cycle-b", encoder.SYMLINK, b"cycle-a", mode=0o777, seconds=1730000003),
        E(b"/dir", encoder.DIRECTORY, mode=0o3770, uid=1234, gid=5678,
          seconds=10413792000, nanoseconds=987654321, xattrs=((b"user.directory", binary),)),
        E(b"/dir/empty", encoder.REGULAR, mode=0o640, uid=1234, gid=5678, seconds=1730000004),
        E(b"/dir/payload", encoder.REGULAR, payload, mode=0o6754, uid=65538, gid=131075,
          seconds=-2147483648, nanoseconds=999999999, xattrs=((b"user.binary", binary),)),
        E(b"/opaque", encoder.SYMLINK, b"/../missing/\xff/../../outside", mode=0o777,
          uid=1234, gid=5678, seconds=10413792000, nanoseconds=123456789),
        E(b"/self", encoder.SYMLINK, b"self", mode=0o777, seconds=1730000005),
    ]
    if include_lost_found:
        entries.append(E(b"/lost+found", encoder.DIRECTORY, mode=0o700, uid=0, gid=0,
                         seconds=-1234, nanoseconds=234567890))
    return encoder.encode(entries), entries, binary, payload


class InstallerExt4ImportTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("clang++", "nm", "debugfs", "e2fsck"):
            if not shutil.which(tool):
                raise unittest.SkipTest(tool + " is required")
        cls.work = Path(tempfile.mkdtemp(prefix="xj380-installer-ext4-import-"))
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.report = {"scope": __doc__, "work": str(cls.work), "checks": [], "cuts": []}
        cls.binary = cls.work / "importer"
        host_include = cls.work / "include/installer"
        host_include.mkdir(parents=True)
        # Keep hosted C++ headers independent from this kernel's libc shims.
        for header in ("package.h", "ext4_import.h", "progress.h"):
            shutil.copyfile(ROOT / "OpenXJ380/include/installer" / header, host_include / header)
        units = ("native", "journal", "write", "directory_index", "directory_hash", "mapping", "orphan",
                 "xattr", "attributes", "namespace", "format")
        cls.source_paths = [INSTALLER / "package.cpp", INSTALLER / "ext4_import.cpp",
                            ROOT / "OpenXJ380/include/installer/ext4_import.h",
                            ROOT / "tests/installer_ext4_import_harness.cpp",
                            ROOT / "tests/test_installer_ext4_import.py", ROOT / "tools/make_pak.py"]
        cls.source_paths.extend(CORE / (unit + ".cpp") for unit in units)
        cls.report["compile_sources"] = {
            str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in cls.source_paths}
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", host_include.parent,
            ROOT / "tests/installer_ext4_import_harness.cpp", INSTALLER / "package.cpp",
            INSTALLER / "ext4_import.cpp", *(CORE / (unit + ".cpp") for unit in units),
            "-o", cls.binary, timeout=120)
        cls.report["harness_sha256"] = hashlib.sha256(cls.binary.read_bytes()).hexdigest()
        package, cls.entries, cls.attribute, cls.payload = fixture()
        cls.package = cls.work / "full.pak"
        cls.package.write_bytes(package)
        cls.base = cls.work / "fresh32.img"
        cls.command("format", cls.base, 32, 4)

    @classmethod
    def tearDownClass(cls):
        cls.report["final_sources"] = {
            str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in cls.source_paths}
        cls.report["sources_unchanged"] = cls.report["compile_sources"] == cls.report["final_sources"]
        (cls.work / "results.json").write_text(json.dumps(cls.report, indent=2) + "\n")
        print("\nNative ext4 import evidence:", cls.work / "results.json")
        assert cls.report["sources_unchanged"], "sources changed during the actual-TU run; preserve evidence and rerun"

    @classmethod
    def command(cls, *arguments, **options):
        return run(cls.binary, *arguments, env=cls.environment, timeout=90, **options)

    def fsck(self, image, recover=False):
        result = run("e2fsck", "-fy" if recover else "-fn", image,
                     accepted=(0, 1) if recover else (0,), timeout=90)
        log = result.stdout + result.stderr
        self.assertIn(b"Pass 5:", log)
        return log.decode(errors="replace")

    def inode(self, image, path):
        stat = run("debugfs", "-R", "stat " + os.fsdecode(path), image).stdout
        match = re.search(rb"Inode:\s+(\d+)", stat)
        self.assertIsNotNone(match, stat)
        number = int(match[1])
        with image.open("rb") as stream:
            stream.seek(1024)
            superblock = stream.read(1024)
            per_group = struct.unpack_from("<I", superblock, 40)[0]
            group, local = divmod(number - 1, per_group)
            stream.seek(4096 + group * 64)
            descriptor = stream.read(64)
            table = struct.unpack_from("<I", descriptor, 8)[0] | struct.unpack_from("<I", descriptor, 40)[0] << 32
            stream.seek(table * 4096 + local * 256)
            inode = stream.read(256)
        return number, inode

    def check_linux_metadata(self, image):
        identities = {}
        entries = {entry.path: entry for entry in self.entries}
        for entry in self.entries:
            number, inode = self.inode(image, entry.path)
            identities[entry.path] = number
            canonical = entries[entry.link] if entry.kind == encoder.HARDLINK else entry
            self.assertEqual(struct.unpack_from("<H", inode)[0] & 0o7777, canonical.mode)
            self.assertEqual(struct.unpack_from("<H", inode, 2)[0] |
                             struct.unpack_from("<H", inode, 0x78)[0] << 16, canonical.uid)
            self.assertEqual(struct.unpack_from("<H", inode, 0x18)[0] |
                             struct.unpack_from("<H", inode, 0x7a)[0] << 16, canonical.gid)
            extra = struct.unpack_from("<I", inode, 0x88)[0]
            seconds = struct.unpack_from("<i", inode, 0x10)[0] + ((extra & 3) << 32)
            self.assertEqual((seconds, extra >> 2), (canonical.seconds, canonical.nanoseconds))
            if canonical.kind == encoder.SYMLINK:
                self.assertLess(len(canonical.payload), 60)
                self.assertEqual(inode[0x28:0x28 + len(canonical.payload)], canonical.payload)
        self.assertEqual(identities[b"/a-forward"], identities[b"/dir/payload"])
        self.assertEqual(identities[b"/b-symlink-alias"], identities[b"/opaque"])
        self.assertEqual(identities[b"/lost+found"], 11)
        self.assertEqual(run("debugfs", "-R", "cat /dir/payload", image).stdout, self.payload)
        for path, name in (("/", "user.root"), ("/dir", "user.directory"), ("/dir/payload", "user.binary")):
            target = self.work / (name + ".bin")
            run("debugfs", "-R", f"ea_get -f {target} {path} {name}", image)
            self.assertEqual(target.read_bytes(), self.attribute)
        with image.open("rb") as stream:
            stream.seek(1024)
            superblock = stream.read(1024)
        self.assertEqual(struct.unpack_from("<I", superblock, 96)[0] & 4, 0)  # RECOVER clear.
        self.assertEqual(struct.unpack_from("<I", superblock, 0xE8)[0], 0)  # No orphan head.

    def test_01_metadata_identity_opaque_links_and_small_last_group(self):
        for mib, journal in ((32, 4), (129, 5)):
            with self.subTest(mib=mib, journal_mib=journal):
                base = self.base if mib == 32 else self.work / "fresh129.img"
                if mib != 32:
                    self.command("format", base, mib, journal)
                self.fsck(base)
                image = self.work / f"imported{mib}.img"
                message = self.command("apply", self.package, base, image).stdout.decode()
                self.assertIn("IMPORTED 120003 bytes", message)
                self.assertIn("ATTRIBUTE_BATCHES 1 INODES 9 ", message)
                self.fsck(image)
                self.check_linux_metadata(image)
                self.command("inspect", self.package, image)
                self.report["checks"].append(f"native-format-{mib}-j{journal}-full-import-linux-metadata-fsck")
                if mib == 32:
                    (self.work / "baseline.txt").write_text(message)

    def test_07_attribute_batches_cross_full_and_partial_boundaries(self):
        E = encoder.Entry
        entries = [
            E(b"/", encoder.DIRECTORY, mode=0o2750, uid=65538, gid=131075,
              seconds=-1, nanoseconds=123456789),
            E(b"/alias", encoder.HARDLINK, mode=0, link=b"/dir/file-000"),
            E(b"/dir", encoder.DIRECTORY, mode=0o3770, uid=1234, gid=5678,
              seconds=-1234, nanoseconds=271),
            E(b"/link", encoder.SYMLINK, b"dir/file-001", mode=0o777, seconds=1730000000),
        ]
        entries += [E(f"/dir/file-{i:03}".encode(), encoder.REGULAR, f"batch-{i}".encode(),
                      mode=0o6754, uid=65538 + i, gid=131075 + i,
                      seconds=1730000000 + i, nanoseconds=17 + i) for i in range(130)]
        source, image = self.work / "multi-batch.pak", self.work / "multi-batch.img"
        source.write_bytes(encoder.encode(entries))
        message = self.command("apply", source, self.base, image).stdout.decode()
        self.assertIn("ATTRIBUTE_BATCHES 3 INODES 133 ", message)
        self.fsck(image)
        self.command("inspect", source, image)
        number, raw = self.inode(image, b"/dir/file-000")
        alias, alias_raw = self.inode(image, b"/alias")
        self.assertEqual((number, raw), (alias, alias_raw))
        self.assertEqual(struct.unpack_from("<H", raw)[0], 0o106754)
        self.assertEqual(struct.unpack_from("<H", raw, 0x1A)[0], 2)
        for path, seconds, nanoseconds in ((b"/", -1, 123456789), (b"/dir", -1234, 271)):
            _, raw = self.inode(image, path)
            extra = struct.unpack_from("<I", raw, 0x88)[0]
            self.assertEqual(struct.unpack_from("<i", raw, 0x10)[0] + ((extra & 3) << 32), seconds)
            self.assertEqual(extra >> 2, nanoseconds)
        self.report["checks"].append("133-canonical-inodes-three-batches-hardlinks-final-modes-parent-times")

    def test_08_small_file_batches_expand_directories_and_split_capacity_retries(self):
        E = encoder.Entry
        entries = [E(b"/", encoder.DIRECTORY, mode=0o755),
                   E(b"/indexed", encoder.DIRECTORY, mode=0o2750, uid=123, gid=456,
                     seconds=-17, nanoseconds=123)]
        entries += [E(f"/indexed/file-{i:04}".encode(), encoder.REGULAR,
                      bytes([i % 251]) * (16384 if i < 16 else 1024), mode=0o6750,
                      uid=70000 + i, gid=80000 + i, seconds=1730000000 + i)
                    for i in range(900)]
        source, image = self.work / "small-directory-growth.pak", self.work / "small-directory-growth.img"
        source.write_bytes(encoder.encode(entries))
        message = self.command("apply", source, self.base, image).stdout.decode()
        match = re.search(r"SMALL_BATCHES (\d+) FILES (\d+) ATTEMPTS (\d+)", message)
        self.assertIsNotNone(match, message)
        batches, files, attempts = map(int, match.groups())
        self.assertEqual(files, 900)
        self.assertLess(batches, 100)
        self.assertGreater(attempts, batches)  # Inline 16 x 16 KiB exceeds the image budget.
        self.fsck(image)
        self.command("inspect", source, image)
        _, directory = self.inode(image, b"/indexed")
        self.assertTrue(struct.unpack_from("<I", directory, 0x20)[0] & 0x1000)
        self.report["checks"].append("900-small-files-index-growth-atomic-capacity-split-linux-fsck")

    def test_02_missing_lost_found_retains_factory_inode(self):
        package, _, _, _ = fixture(include_lost_found=False)
        source = self.work / "no-lostfound.pak"
        source.write_bytes(package)
        image = self.work / "no-lostfound.img"
        self.command("apply", source, self.base, image)
        self.fsck(image)
        number, _ = self.inode(image, b"/lost+found")
        self.assertEqual(number, 11)
        self.report["checks"].append("missing-lostfound-retained")

    def test_03_zero_io_package_budget_target_and_capability_refusals(self):
        root = dict(path=b"/", kind=2)
        negatives = {
            "legacy": (struct.pack("<8sQ", encoder.LEGACY_MAGIC, 0), -95),
            "acl": (raw_package([dict(root, attrs=xattr(b"system.posix_acl_access", b"acl"), attr_count=1)]), -95),
            "trusted": (raw_package([dict(root, attrs=xattr(b"trusted.key", b"private"), attr_count=1)]), -95),
            "capability": (raw_package([dict(root, attrs=xattr(b"security.capability", b"caps"), attr_count=1)]), -95),
            "unknown-ea": (raw_package([dict(root, attrs=xattr(b"mystery.key"), attr_count=1)]), -95),
            "symlink-ea": (raw_package([root, dict(path=b"/link", kind=3, payload=b"missing",
                                                   attrs=xattr(b"user.key", b"value"), attr_count=1)]), -95),
            "duplicate": (raw_package([root, dict(path=b"/x"), dict(path=b"/x")]), -22),
            "missing-parent": (raw_package([root, dict(path=b"/absent/file")]), -22),
            "parent-symlink": (raw_package([root, dict(path=b"/a", kind=3, payload=b"/outside"),
                                              dict(path=b"/a/file")]), -22),
            "lostfound-type": (raw_package([root, dict(path=b"/lost+found")]), -17),
        }
        corrupt = bytearray(self.package.read_bytes())
        corrupt[-1] ^= 1
        negatives["body-crc"] = (corrupt, -22)
        for name, (data, expected) in negatives.items():
            with self.subTest(refusal=name):
                path = self.work / (name + ".pak")
                path.write_bytes(data)
                self.assertIn(b"ZERO TARGET IO", self.command("reject", path, expected).stdout)
        self.assertIn(b"PURE BUDGET", self.command("budget", self.package).stdout)
        for kind in ("read", "write", "flush", "geometry", "capacity", "nonfresh", "lostfound-content", "dirty"):
            with self.subTest(target=kind):
                self.assertIn(b"ZERO WRITES AND FLUSHES",
                              self.command("target-reject", self.package, self.base, kind).stdout)
        self.report["checks"].append({"package-refusals-zero-target-io": list(negatives),
                                      "target-refusals-zero-write-flush": 8, "pure-budget": True})

    def test_04_first_error_stop_and_native_linux_recovery_prefixes(self):
        baseline = self.work / "baseline.txt"
        if not baseline.exists():
            image = self.work / "fault-baseline.img"
            baseline.write_text(self.command("apply", self.package, self.base, image).stdout.decode())
        line = next(line for line in baseline.read_text().splitlines() if line.startswith("CUTS"))
        cuts = [(int(item.split(":")[0]), item) for item in line.split()[1:]]
        self.assertGreaterEqual(len(cuts), 7)
        for model in (0, 1):
            for cut, description in cuts:
                with self.subTest(model=model, cut=description):
                    stem = f"cut{cut}-model{model}"
                    crash = self.work / (stem + ".crash.img")
                    native = self.work / (stem + ".native.img")
                    linux = self.work / (stem + ".linux.img")
                    message = self.command("fault", self.package, self.base, crash, cut, model).stdout.decode()
                    self.assertIn("FIRST ERROR STOP REAPPLY ZERO IO", message)
                    committed = int(re.search(r"COMMITTED (\d+)", message)[1])
                    crash_hash = hashlib.sha256(crash.read_bytes()).hexdigest()
                    recovered = self.command("recover", self.package, crash, native).stdout.decode()
                    native_view = re.search(r"VIEW (\d+) BYTES (\d+)", recovered)
                    self.assertIsNotNone(native_view)
                    self.assertGreaterEqual(int(native_view[2]), committed)
                    native_fsck = self.fsck(native)
                    shutil.copyfile(crash, linux)
                    linux_recovery = self.fsck(linux, recover=True)
                    linux_fsck = self.fsck(linux)
                    inspected = self.command("inspect-partial", self.package, linux).stdout.decode()
                    linux_view = re.search(r"VIEW (\d+) BYTES (\d+)", inspected)
                    self.assertEqual(native_view.groups(), linux_view.groups())
                    self.report["cuts"].append({"cut": description, "model": model,
                                               "crash_sha256": crash_hash, "committed": committed,
                                               "view": list(native_view.groups()), "first_error_stop": True,
                                               "native_fsck": native_fsck, "linux_recovery": linux_recovery,
                                               "linux_fsck": linux_fsck})
                    # Successful cross-recovery evidence is compact; retain failed images intact.
                    for image in (crash, native, linux):
                        image.unlink()

    def test_05_freestanding_import_object_dependencies(self):
        output = self.work / "ext4_import.freestanding.o"
        run("clang++", "-std=gnu++17", "-O2", "-ffreestanding", "-fno-builtin", "-nostdinc", "-nostdlib",
            "-fno-exceptions", "-fno-rtti", "-fno-stack-protector", "-mno-red-zone",
            "-I", ROOT / "OpenXJ380/include", "-c", INSTALLER / "ext4_import.cpp", "-o", output)
        symbols = run("nm", "-u", "-C", output).stdout.decode()
        self.assertNotRegex(symbols, r"(?:malloc|calloc|realloc|free|operator new|operator delete|__cxa|std::)")
        for line in symbols.splitlines():
            self.assertRegex(line, r" U (?:xjext4::|xjpak2::)")
        self.report["checks"].append({"freestanding-undefined-symbols": symbols.splitlines()})

    def test_06_pure_prepare_arena_and_native_link_limit(self):
        self.assertIn(b"6 ARENA REFUSALS ZERO TARGET IO PACKAGE UNCHANGED",
                      self.command("arena-refusals", self.package).stdout)
        E = encoder.Entry
        for aliases, expected in ((64999, 0), (65000, -31)):
            entries = [E(b"/", encoder.DIRECTORY, mode=0o755)]
            entries += [E(f"/a{index:05d}".encode(), encoder.HARDLINK, mode=0, link=b"/z")
                        for index in range(aliases)]
            entries.append(E(b"/z", encoder.REGULAR, b"x", mode=0o600))
            path = self.work / f"link-limit-{aliases}.pak"
            path.write_bytes(encoder.encode(entries))
            self.assertIn(f"RESULT {expected}".encode(), self.command("prepare-count", path, expected).stdout)
        self.report["checks"].append({"pure-arena-refusals": 6,
                                      "native-link-limit": ["65000 accepted", "65001 EMLINK"],
                                      "no-target-io": True})


if __name__ == "__main__":
    unittest.main()
