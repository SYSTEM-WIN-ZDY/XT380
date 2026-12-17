#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise ISO admission with sparse large inputs, without allocating GiB."""
import importlib.util
from pathlib import Path
import subprocess
import struct
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("installer_iso_preflight", ROOT / "tools/check_installer_payloads.py")
preflight = importlib.util.module_from_spec(spec)
spec.loader.exec_module(preflight)


class InstallerIsoPreflightTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="xj380-installer-iso-preflight-")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.root = self.package("installer-root.pak", 16)
        self.system = self.package("system-payload.pak", 16)

    def package(self, name, size, magic=b"XJPAK10\0"):
        path = self.work / name
        with path.open("wb") as stream:
            stream.write(magic)
            stream.truncate(size)
        return path

    def test_product_and_provider_limits_match(self):
        product = ROOT / "include/efi/installer_handoff.h"
        provider = ROOT / "OpenXJ380/include/efi/installer_handoff.h"
        self.assertEqual(product.read_bytes(), provider.read_bytes())
        self.assertEqual(preflight.read_limits(product), (4 << 30, 8 << 30))
        root_product = ROOT / "include/installer/root_limits.h"
        root_provider = ROOT / "OpenXJ380/include/installer/root_limits.h"
        self.assertEqual(root_product.read_bytes(), root_provider.read_bytes())
        self.assertEqual(preflight.read_root_limits(root_product), (32768, 256 << 20, 1024, 4096))

    def sparse_root(self, payload_bytes):
        path = b"/file"
        with self.root.open("wb") as stream:
            stream.write(struct.pack("<8sQ", b"XJPAK10\0", 1))
            stream.write(struct.pack("<HHIQ", len(path), 1, 0o644, payload_bytes))
            stream.write(path)
            stream.truncate(stream.tell() + payload_bytes)
        return self.root

    def test_root_budget_counts_payload_metadata_and_implicit_root(self):
        maximum_data = (256 << 20) - 4096 - 2 * 1024
        self.sparse_root(maximum_data)
        self.assertEqual(preflight.check_root_memory_budget(self.root), (2, maximum_data, 256 << 20))
        self.sparse_root(maximum_data + 1)
        with self.assertRaisesRegex(ValueError, "root memory budget exceeded.*estimated=268435457"):
            preflight.check_payloads(self.root, self.system)
        # The reported 71-MiB bootstrap root now fits without removing resources.
        self.sparse_root(74485624)
        self.assertEqual(preflight.check_root_memory_budget(self.root), (2, 74485624, 74491768))

    def test_root_record_lengths_and_entry_limit_are_bounded(self):
        self.root.write_bytes(struct.pack("<8sQ", b"XJPAK10\0", 32768))
        with self.assertRaisesRegex(ValueError, "root entry limit exceeded"):
            preflight.check_root_memory_budget(self.root)
        self.sparse_root(10)
        with self.root.open("r+b") as stream:
            stream.truncate(self.root.stat().st_size - 1)
        with self.assertRaisesRegex(ValueError, "truncated installer root payload"):
            preflight.check_root_memory_budget(self.root)
        self.sparse_root(0)
        with self.root.open("ab") as stream:
            stream.write(b"trailing")
        with self.assertRaisesRegex(ValueError, "trailing installer root bytes"):
            preflight.check_root_memory_budget(self.root)

    def test_oversized_ram_root_preserves_existing_iso_and_stage(self):
        efi, kernel = self.work / "BOOTX64.efi", self.work / "kernel.krl"
        efi.write_bytes(b"fixture")
        kernel.write_bytes(b"fixture")
        stage = self.work / "iso-root"
        stage.mkdir()
        sentinel = stage / "sentinel"
        sentinel.write_bytes(b"existing stage")
        iso = self.work / "XJ380-installer.iso"
        iso.write_bytes(b"existing ISO")
        self.sparse_root(256 << 20)
        result = subprocess.run(["sh", str(ROOT / "tools/make_installer_iso.sh"), str(stage),
                                 str(efi), str(kernel), str(self.root), str(self.system)],
                                cwd=self.work, capture_output=True, text=True, timeout=10)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("root memory budget exceeded", result.stderr)
        self.assertEqual(sentinel.read_bytes(), b"existing stage")
        self.assertEqual(iso.read_bytes(), b"existing ISO")

    def test_current_size_and_largest_fat32_file_are_admitted(self):
        for size in (2385356109, (4 << 30) - 1):
            with self.subTest(size=size):
                self.package(self.system.name, size)
                self.assertEqual(preflight.check_payloads(self.root, self.system), (16, size))

    def test_loader_and_fat32_limits_have_distinct_errors(self):
        for size, message in (((4 << 30) + 1, "loader per-package limit"),
                              (4 << 30, "FAT32 single-file limit")):
            with self.subTest(size=size):
                self.package(self.system.name, size)
                with self.assertRaisesRegex(ValueError, message):
                    preflight.check_payloads(self.root, self.system)

    def test_combined_limit_is_read_from_the_handoff_header(self):
        header = self.work / "handoff.h"
        header.write_text("#define XJ_INSTALLER_PACKAGE_MAX 64ULL\n"
                          "#define XJ_INSTALLER_PACKAGES_MAX 32ULL\n")
        self.assertEqual(preflight.check_payloads(self.root, self.system, header), (16, 16))
        self.package(self.system.name, 17)
        with self.assertRaisesRegex(ValueError, "combined limit is 32 bytes"):
            preflight.check_payloads(self.root, self.system, header)
        header.write_text("#define XJ_INSTALLER_PACKAGE_MAX UNKNOWN\n")
        with self.assertRaisesRegex(ValueError, "cannot read XJ_INSTALLER_PACKAGE_MAX"):
            preflight.check_payloads(self.root, self.system, header)

    def test_missing_empty_and_unsupported_packages_are_refused(self):
        cases = ((0, b"", "empty installer package"),
                 (16, b"NOTAPAK!", "unsupported installer package header"),
                 (8, b"XJPAK10\0", "truncated installer package header"),
                 (16, b"XJPAK20\0", "truncated installer package header"))
        for size, magic, message in cases:
            with self.subTest(size=size, magic=magic):
                self.package(self.system.name, size, magic)
                with self.assertRaisesRegex(ValueError, message):
                    preflight.check_payloads(self.root, self.system)
        self.system.unlink()
        with self.assertRaisesRegex(ValueError, "missing installer package"):
            preflight.check_payloads(self.root, self.system)
        self.package(self.system.name, 64, b"XJPAK20\0")
        self.assertEqual(preflight.check_payloads(self.root, self.system), (16, 64))
        self.package(self.root.name, 64, b"XJPAK20\0")
        with self.assertRaisesRegex(ValueError, "expected PAK1"):
            preflight.check_payloads(self.root, self.system)

    def test_actual_iso_entry_refuses_before_modifying_existing_outputs(self):
        efi, kernel = self.work / "BOOTX64.efi", self.work / "kernel.krl"
        efi.write_bytes(b"fixture")
        kernel.write_bytes(b"fixture")
        stage = self.work / "iso-root"
        stage.mkdir()
        sentinel = stage / "sentinel"
        sentinel.write_bytes(b"existing stage")
        iso = self.work / "XJ380-installer.iso"
        iso.write_bytes(b"existing ISO")
        self.package(self.system.name, 4 << 30)
        result = subprocess.run(["sh", str(ROOT / "tools/make_installer_iso.sh"), str(stage),
                                 str(efi), str(kernel), str(self.root), str(self.system)],
                                cwd=self.work, capture_output=True, text=True, timeout=10)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("installer ISO preflight failed", result.stderr)
        self.assertIn("FAT32 single-file limit", result.stderr)
        self.assertIn("4294967296 bytes", result.stderr)
        self.assertEqual(sentinel.read_bytes(), b"existing stage")
        self.assertEqual(iso.read_bytes(), b"existing ISO")
        self.assertFalse(list(self.work.glob("XJ380-installer.iso.tmp.*")))


if __name__ == "__main__":
    unittest.main()
