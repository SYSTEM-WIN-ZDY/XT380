# SPDX-License-Identifier: Apache-2.0
import importlib.util
import json
import os
from pathlib import Path
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/kernel/installer/package.cpp"
HEADER = ROOT / "OpenXJ380/include"
spec = importlib.util.spec_from_file_location("encoder", ROOT / "tools/make_pak.py")
encoder = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = encoder
spec.loader.exec_module(encoder)


def raw_package(entries, **header_changes):
    body = bytearray()
    for index, entry in enumerate(entries, 1):
        path, payload = entry["path"], entry.get("payload", b"")
        attrs = entry.get("attrs", b"")
        body += struct.pack("<QIHHQQIIIIqII", entry.get("size", 64 + len(path) + len(payload) + len(attrs)),
                            len(path), entry.get("kind", 1), entry.get("attr_count", 0),
                            entry.get("id", index), len(payload), entry.get("mode", 0o644),
                            entry.get("uid", 123), entry.get("gid", 456), entry.get("nsec", 17),
                            entry.get("sec", 1730000000), len(attrs), entry.get("reserved", 0))
        body += path + payload + attrs
    inodes = sum(e.get("kind", 1) != 4 for e in entries)
    data = sum(len(e.get("payload", b"")) for e in entries if e.get("kind", 1) == 1)
    header = struct.pack("<8sIIQQQQIII", header_changes.get("magic", encoder.MAGIC),
                         header_changes.get("version", 2), 64, header_changes.get("total", len(body) + 64),
                         header_changes.get("count", len(entries)), header_changes.get("inodes", inodes),
                         header_changes.get("data", data), header_changes.get("flags", 0),
                         header_changes.get("reserved", 0), encoder.crc32c(body))
    return header + struct.pack("<I", encoder.crc32c(header)) + body


def xattr(name, value=b"", flags=0):
    return struct.pack("<HHI", len(name), flags, len(value)) + name + value


def alias(path, identity):
    return dict(path=path, kind=4, id=identity, mode=0, uid=0, gid=0, sec=0, nsec=0)


def run(*args, **kwargs):
    result = subprocess.run(list(map(str, args)), capture_output=True, **kwargs)
    if result.returncode:
        raise AssertionError((args, result.returncode, result.stdout.decode(errors="replace"),
                              result.stderr.decode(errors="replace")))
    return result


def matrix():
    with tempfile.TemporaryDirectory(prefix="xj380-pak2-host-") as temporary:
        work = Path(temporary)
        binary = work / "parser"
        host_headers = work / "include"
        (host_headers / "installer").mkdir(parents=True)
        shutil.copyfile(HEADER / "installer/package.h", host_headers / "installer/package.h")
        run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", host_headers, CORE, ROOT / "tests/installer_package_harness.cpp",
            "-o", binary)
        environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                           UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        checked = []
        parser_cases = 0
        for relative in ("tools/make_pak.py", "include/installer/package.h", "docs/INSTALLER_PACKAGES.md"):
            assert (ROOT / relative).read_bytes() == (ROOT / "OpenXJ380" / relative).read_bytes()
        checked.append("provider-header-encoder-docs-mirrors")

        def check(name, data, expected=0, *extra):
            nonlocal parser_cases
            parser_cases += 1
            path = work / (name + ".pak")
            path.write_bytes(data)
            result = run(binary, path, expected, *extra, env=environment)
            checked.append(name)
            return result.stdout

        root = dict(path=b"/", kind=2, mode=0o750)
        file = dict(path=b"/file", payload=b"hello\0world", attrs=xattr(b"user.binary", b"\0\xff"), attr_count=1)
        good = raw_package([root, file])
        message = check("metadata-binary-xattr", good)
        assert b" 123 456 1730000000 17 1 11 " in message
        # Target contents are opaque, not install-time traversal dependencies.
        links = [root, dict(path=b"/absolute", kind=3, payload=b"/etc/passwd"),
                 dict(path=b"/cycle-a", kind=3, payload=b"cycle-b"),
                 dict(path=b"/cycle-b", kind=3, payload=b"cycle-a"),
                 dict(path=b"/dangling", kind=3, payload=b"missing"),
                 dict(path=b"/raw", kind=3, payload=b"../\xff/../../outside"),
                 dict(path=b"/self", kind=3, payload=b"self")]
        check("opaque-absolute-dotdot-dangling-cycle-self-targets", raw_package(links))
        check("regular-hardlink", raw_package([root, dict(path=b"/a", payload=b"123"), alias(b"/b", 2)]))
        check("symlink-hardlink", raw_package([root, dict(path=b"/a", kind=3, payload=b"../no"), alias(b"/b", 2)]))
        check("forward-canonical-hardlink", raw_package([root, alias(b"/a", 3), dict(path=b"/b", payload=b"x")]))
        check("nonutf8-filename", raw_package([root, dict(path=b"/\xff", payload=b"raw-name")]))
        for name, seconds, nanoseconds in [("pre-epoch", -1, 123456789),
                                           ("minimum-native-time", -0x80000000, 0),
                                           ("beyond2262", 10413792000, 123456789),
                                           ("maximum-native-time", 0x37FFFFFFF, 999999999)]:
            check(name, raw_package([dict(root, sec=seconds, nsec=nanoseconds)]))
        maximum_path = []
        path = b""
        for length in [255] * 15 + [254]:
            path += b"/" + b"a" * length
            maximum_path.append(dict(path=path, kind=2))
        assert len(path) == 4095
        check("maximum4095-entry-path", raw_package([root] + maximum_path))
        check("maximum4095-opaque-target", raw_package([root, dict(path=b"/link", kind=3, payload=b"x" * 4095)]))
        negatives = []
        for name, path in [("relative", b"relative"), ("embedded-nul", b"/foo\0bar"),
                           ("dot-component", b"/./file"), ("dotdot-component", b"/../file"),
                           ("double-slash", b"//file"), ("trailing-slash", b"/file/"),
                           ("component256", b"/" + b"a" * 256)]:
            negatives.append((name, raw_package([root, dict(path=path)]), -22))
        negatives += [
            ("duplicate-path", raw_package([root, file, file]), -22),
            ("unsorted-path", raw_package([root, dict(path=b"/z"), dict(path=b"/a")]), -22),
            ("missing-parent", raw_package([root, dict(path=b"/missing/file")]), -22),
            ("regular-parent", raw_package([root, dict(path=b"/a"), dict(path=b"/a/file")]), -22),
            ("symlink-parent-escape", raw_package([root, dict(path=b"/a", kind=3, payload=b"/etc"),
                                                 dict(path=b"/a/passwd")]), -22),
            ("hardlink-parent", raw_package([root, alias(b"/a", 4), dict(path=b"/a/file"),
                                            dict(path=b"/z")]), -22),
            ("root-is-file", raw_package([dict(path=b"/")]), -22),
            ("root-missing", raw_package([dict(path=b"/file")]), -22),
            ("dir-payload", raw_package([dict(root, payload=b"x")]), -22),
            ("zero-target", raw_package([root, dict(path=b"/a", kind=3)]), -22),
            ("nul-target", raw_package([root, dict(path=b"/a", kind=3, payload=b"a\0b")]), -22),
            ("bad-mode", raw_package([dict(root, mode=0x8000)]), -22),
            ("below-native-time-profile", raw_package([dict(root, sec=-0x80000001)]), -22),
            ("time-overflow-profile", raw_package([dict(root, sec=0x380000000)]), -22),
            ("nanosecond-overflow", raw_package([dict(root, nsec=1000000000)]), -22),
            ("entry-reserved", raw_package([dict(root, reserved=1)]), -22),
            ("entry-size-overflow", raw_package([dict(root, size=(1 << 64) - 1)]), -22),
            ("signed64-min-time", raw_package([dict(root, sec=-(1 << 63))]), -22),
            ("signed64-max-time", raw_package([dict(root, sec=(1 << 63) - 1)]), -22),
            ("entry-path4096", raw_package([root, dict(path=b"/" + b"/".join([b"a" * 255] * 16))]), -22),
            ("entry-depth129", raw_package([root, dict(path=b"/" + b"/".join([b"a"] * 129))]), -22),
            ("symlink-target4096", raw_package([root, dict(path=b"/a", kind=3, payload=b"x" * 4096)]), -22),
            ("inode-count-mismatch", raw_package([root], inodes=2), -22),
            ("data-count-mismatch", raw_package([root], data=1), -22),
            ("total-size-mismatch", raw_package([root], total=999), -22),
            ("huge-count", raw_package([root], count=(1 << 64) - 1), -7),
            ("unknown-header-flags", raw_package([root], flags=1), -22),
            ("header-reserved", raw_package([root], reserved=1), -22),
            ("unknown-version", raw_package([root], version=3), -22),
            ("bad-magic", raw_package([root], magic=b"NOTPAK2\0"), -95),
            ("hardlink-self-cycle", raw_package([root, alias(b"/a", 2)]), -40),
            ("hardlink-cycle", raw_package([root, alias(b"/a", 3), alias(b"/b", 2)]), -40),
            ("hardlink-dir", raw_package([root, alias(b"/a", 1)]), -22),
            ("hardlink-zero-id", raw_package([root, alias(b"/a", 0)]), -22),
            ("hardlink-outside-id", raw_package([root, alias(b"/a", 99)]), -22),
            ("hardlink-own-mode", raw_package([root, dict(alias(b"/a", 3), mode=0o777), dict(path=b"/b")]), -22),
            ("canonical-id-mismatch", raw_package([dict(root, id=2)]), -22),
        ]
        for name, attrs, count, error in [
            ("xattr-unknown", xattr(b"mystery.key"), 1, -95),
            ("xattr-acl", xattr(b"system.posix_acl_access", b"acl"), 1, -95),
            ("xattr-capability-default", xattr(b"security.capability", b"caps"), 1, -95),
            ("xattr-trusted-default", xattr(b"trusted.key"), 1, -95),
            ("xattr-empty-user-key", xattr(b"user."), 1, -95),
            ("xattr-nul", xattr(b"user.a\0b"), 1, -22),
            ("xattr-duplicate", xattr(b"user.a") * 2, 2, -22),
            ("xattr-unsorted", xattr(b"user.z") + xattr(b"user.a"), 2, -22),
            ("xattr-flags", xattr(b"user.a", flags=1), 1, -22),
            ("xattr-truncated", xattr(b"user.a", b"value")[:-1], 1, -22),
            ("xattr-budget", xattr(b"user.a", b"v" * 3968), 1, -7),
            ("xattr-count-limit", xattr(b"user.a"), 33, -7),
        ]:
            negatives.append((name, raw_package([dict(root, attrs=attrs, attr_count=count)]), error))
        for name, data, error in negatives:
            check(name, data, error)
        corrupted = bytearray(good); corrupted[60] ^= 1
        check("header-crc", corrupted, -22)
        corrupted = bytearray(good); corrupted[-1] ^= 1
        check("body-crc", corrupted, -22)
        check("inode-budget", good, -28, 1)
        for length in (0, 1, 8, 15, 16, 63, 64, 80, len(good) - 1):
            check("truncated-" + str(length), good[:length], -22)
        check("trusted-explicit-policy", raw_package([dict(root, attrs=xattr(b"trusted.key"), attr_count=1)]),
              0, 4096, "allow-trusted")
        check("security-explicit-policy", raw_package([dict(root, attrs=xattr(b"security.capability"), attr_count=1)]),
              0, 4096, "allow-trusted", "allow-security")
        check("acl-still-denied-with-protected-optin",
              raw_package([dict(root, attrs=xattr(b"system.posix_acl_access"), attr_count=1)]),
              -95, 4096, "allow-trusted", "allow-security")
        # PAK1 has no owner/time fields. Expose only Mode presence, no invented
        # owner/time values. Unsorted legacy input is normalized in caller arena.
        legacy = struct.pack("<8sQ", b"XJPAK10\0", 3)
        for path, kind, mode, data in [(b"/z", 1, 0o600, b"z"), (b"/a", 2, 0o750, b""),
                                       (b"/a/x", 1, 0o640, b"legacy")]:
            legacy += struct.pack("<HHIQ", len(path), kind, mode, len(data)) + path + data
        legacy_message = check("legacy-v1-readonly-compatible", legacy)
        assert legacy_message.startswith(b"VALID 3 4 7 1\n")
        assert b"ENTRY 2 2 1 488 0 0 0 0 0 " in legacy_message
        check("legacy-v1-trailing-bytes", legacy + b"x", -22)
        hostile = struct.pack("<8sQHHIQ", b"XJPAK10\0", 1, 8, 1, 0o644, 0) + b"/../evil"
        check("legacy-v1-dotdot", hostile, -22)
        # Real filesystem encoder preserves inode identity and never follows
        # symlinks, including host-absolute targets and cyclic link pairs.
        tree = work / "tree"; tree.mkdir(); (tree / "dir").mkdir()
        (tree / "dir/file").write_bytes(b"content\0" + bytes(range(256)))
        os.chmod(tree / "dir/file", 0o640)
        os.setxattr(tree / "dir/file", "user.binary", bytes(range(256)) * 2)
        os.link(tree / "dir/file", tree / "hard")
        for name, target in (("absolute", "/etc/shadow"), ("up", "../../outside"), ("dangling", "missing"),
                             ("cycle-a", "cycle-b"), ("cycle-b", "cycle-a")):
            os.symlink(target, tree / name)
        os.link(tree / "up", tree / "symlink-hard", follow_symlinks=False)
        raw_name = os.fsencode(tree) + b"/nonutf-\xff"
        descriptor = os.open(raw_name, os.O_CREAT | os.O_WRONLY, 0o600); os.write(descriptor, b"raw")
        os.close(descriptor)
        collected = sorted(encoder.collect(tree), key=lambda entry: entry.path)
        packed = encoder.encode(collected)
        real_message = check("host-real-tree-metadata-hardlinks-links-xattr", packed)
        assert real_message.count(b"ENTRY 4 ") == 2
        rows = [row.split() for row in real_message.splitlines() if row.startswith(b"ENTRY")]
        identities = {entry.path: index for index, entry in enumerate(collected, 1)}
        for entry, row in zip(collected, rows):
            assert int(row[1]) == entry.kind
            expected_identity = identities[entry.link] if entry.kind == 4 else identities[entry.path]
            assert int(row[2]) == expected_identity
            assert list(map(int, row[4:11])) == [entry.mode, entry.uid, entry.gid, entry.seconds,
                                                entry.nanoseconds, len(entry.xattrs), len(entry.payload)]
            assert int(row[11], 16) == encoder.crc32c(entry.payload)
            assert bytes.fromhex(row[12].decode()) == entry.path
        # CLI rejects unsupported input without replacing an old output file.
        destination = work / "output.pak"; destination.write_bytes(b"old-output")
        os.mkfifo(tree / "unsupported-fifo")
        failed = subprocess.run([sys.executable, str(ROOT / "tools/make_pak.py"), str(tree), str(destination)],
                                capture_output=True)
        assert failed.returncode and destination.read_bytes() == b"old-output"
        checked.append("host-unsupported-inode-fails-without-replacing-output")
        # The historical two-argument CLI keeps PAK1 and reports omitted links.
        legacy_tree = work / "legacy-tree"
        legacy_tree.mkdir()
        (legacy_tree / "dir").mkdir()
        (legacy_tree / "dir/file").write_bytes(b"legacy CLI data")
        os.chmod(legacy_tree / "dir/file", 0o640)
        os.symlink("dir/file", legacy_tree / "file-link")
        os.symlink("dir", legacy_tree / "directory-link")
        default_output = work / "default.pak"
        default_cli = run(sys.executable, ROOT / "tools/make_pak.py", legacy_tree, default_output)
        assert default_output.read_bytes().startswith(encoder.LEGACY_MAGIC)
        assert b"omitted 2 symbolic link(s)" in default_cli.stderr
        default_message = check("legacy-default-cli-compatible", default_output.read_bytes())
        assert b"VALID 2 3 15 1" in default_message
        explicit_output = work / "explicit.pak"
        run(sys.executable, ROOT / "tools/make_pak.py", "--format", "pak2", legacy_tree, explicit_output)
        assert explicit_output.read_bytes().startswith(encoder.MAGIC)
        assert check("pak2-explicit-cli", explicit_output.read_bytes()).count(b"ENTRY 3 ") == 2
        # Fresh default output omits implicit root, including an empty stage.
        empty_tree = work / "empty-tree"; empty_tree.mkdir()
        run(sys.executable, ROOT / "tools/make_pak.py", empty_tree, default_output)
        assert check("legacy-empty-default-stage", default_output.read_bytes()).startswith(b"VALID 0 1 0 1")
        # Failures from validation or late host I/O retain the previous output.
        default_output.write_bytes(b"old-output")
        long_tree = work / "long-tree"; long_tree.mkdir()
        deep = long_tree / ("a" * 255) / ("b" * 255)
        deep.mkdir(parents=True)
        invalid_cli = subprocess.run([sys.executable, str(ROOT / "tools/make_pak.py"), str(long_tree),
                                      str(default_output)], capture_output=True, timeout=5)
        assert invalid_cli.returncode and default_output.read_bytes() == b"old-output"
        checked.append("legacy-path512-prevalidation-preserves-output")
        nested_output = legacy_tree / "nested.pak"; nested_output.write_bytes(b"nested-old")
        invalid_cli = subprocess.run([sys.executable, str(ROOT / "tools/make_pak.py"), str(legacy_tree),
                                      str(nested_output)], capture_output=True, timeout=5)
        assert invalid_cli.returncode and nested_output.read_bytes() == b"nested-old"
        checked.append("output-inside-stage-refused-without-change")
        for failure in ("fsync", "replace"):
            from unittest.mock import patch
            with patch.object(encoder.os, failure, side_effect=OSError("injected late host failure")):
                try:
                    encoder.write_atomic(default_output, b"new-output")
                except OSError:
                    pass
                else:
                    raise AssertionError("injected output failure was ignored")
            assert default_output.read_bytes() == b"old-output"
            assert not list(work.glob(".default.pak.*"))
            checked.append("atomic-output-" + failure + "-failure")
        # Consumer-limited max path may be selected without changing wire format.
        for kind in (encoder.SYMLINK, encoder.HARDLINK):
            try:
                encoder.encode_legacy([encoder.Entry(b"/bad", kind)])
            except ValueError:
                pass
            else:
                raise AssertionError("PAK1 encoded an unsupported link kind")
        checked.append("legacy-encoder-link-kind-refusal")
        # Caller-memory validation is performed before the first arena write.
        check("arena-lifetime-bounds", good, 0, 4096, "allow-trusted", "allow-security", "arena-errors")
        # Mutation smoke tests repair checksums to exercise structural parsing.
        generator = random.Random(380)
        accepted = rejected = 0
        for iteration in range(128):
            data = bytearray(good)
            for _ in range(generator.randrange(1, 5)):
                data[generator.randrange(64, len(data))] ^= 1 << generator.randrange(8)
            struct.pack_into("<I", data, 56, encoder.crc32c(data[64:]))
            struct.pack_into("<I", data, 60, encoder.crc32c(data[:60]))
            message = check("mutation-" + str(iteration), data, "any")
            if message.startswith(b"VALID"):
                accepted += 1
            else:
                rejected += 1
        freestanding = work / "parser.freestanding.o"
        run("clang++", "-std=gnu++17", "-O2", "-ffreestanding", "-fno-builtin", "-nostdinc", "-nostdlib",
            "-fno-exceptions", "-fno-rtti", "-fno-stack-protector", "-mno-red-zone",
            "-I", HEADER, "-c", CORE, "-o", freestanding)
        undefined = run("nm", "-u", freestanding).stdout.decode().splitlines()
        assert all(line.split()[-1] in ("memcpy", "memset") for line in undefined), undefined
        result = {"result": "PASS", "production_parser": True,
                  "target_io_api_present": False, "total_cases": len(checked), "asan_ubsan_parser_cases": parser_cases,
                  "parser_semantic_and_boundary_cases": parser_cases - 128,
                  "host_only_cases": len(checked) - parser_cases,
                  "repaired_crc_mutations": {"accepted": accepted, "rejected": rejected},
                  "freestanding_undefined_symbols": undefined, "checks": checked}

        print(json.dumps({key: value for key, value in result.items() if key != "checks"}, indent=2))


class InstallerPackageTests(unittest.TestCase):
    def test_sanitized_parser_and_encoder_matrix(self):
        for tool in ("clang++", "nm"):
            if not shutil.which(tool):
                self.skipTest(tool + " is required")
        matrix()


if __name__ == "__main__":
    unittest.main()
