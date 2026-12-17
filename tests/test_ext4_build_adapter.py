# SPDX-License-Identifier: Apache-2.0
"""Actual factory-build adapter, native import/format, guard and physical leases."""
import importlib.util
from dataclasses import replace
import os
from pathlib import Path
import shutil
import subprocess
import sys
import struct
import unittest

import test_ext4_format_adapter as format_fixture
from test_block_access import function

ROOT = Path(__file__).resolve().parents[1]


class Ext4BuildAdapterTests(unittest.TestCase):
    fixtures_only = True

    @classmethod
    def setUpClass(cls):
        format_fixture.Ext4FormatAdapterTests.setUpClass.__func__(cls)
        work = cls.work
        for name in ("installer/package.h", "installer/ext4_import.h", "installer/progress.h"):
            target = work / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / "OpenXJ380/include" / name, target)
        source = (ROOT / "OpenXJ380/driver/fs/ext4/ext4.cpp").read_text()
        (work / "build_context.inc").write_text(function(source, "struct BuildContext") + ";\n")
        (work / "build_adapter.inc").write_text("\n".join(function(source, marker) for marker in
            ("static int build_offline(", "int ext4fs_build_node(", "int ext4fs_build_window(")))
        spec = importlib.util.spec_from_file_location("build_adapter_package", ROOT / "tools/make_pak.py")
        encoder = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = encoder
        spec.loader.exec_module(encoder)
        content = bytes((i * 73 + 31) % 251 for i in range(11000))
        entries = [
            encoder.Entry(b"/", encoder.DIRECTORY, mode=0o751, uid=123, gid=456, seconds=-17, nanoseconds=123),
            encoder.Entry(b"/alias", encoder.HARDLINK, mode=0, link=b"/file"),
            encoder.Entry(b"/dangling", encoder.SYMLINK, b"/missing", mode=0o777, seconds=1730000000),
            encoder.Entry(b"/dir", encoder.DIRECTORY, mode=0o750, uid=123, gid=456, seconds=10413792000),
            encoder.Entry(b"/dir/data", encoder.REGULAR, content, mode=0o640, uid=123, gid=456,
                          seconds=10413792000, nanoseconds=987654321,
                          xattrs=((b"user.binary", bytes([0, 0xff, 0x55]) * 200),)),
            encoder.Entry(b"/file", encoder.REGULAR, b"ordinary file", mode=0o600, uid=123, gid=456),
            encoder.Entry(b"/self", encoder.SYMLINK, b"/self", mode=0o777),
        ]
        cls.package = work / "input.pak"
        cls.package.write_bytes(encoder.encode(entries))
        cls.indexed = work / "indexed.pak"
        cls.source_data = work / "source.data"
        external, indexed = bytearray(), []
        for entry in entries:
            if entry.kind == encoder.REGULAR:
                descriptor = struct.pack("<QQII", len(external), len(entry.payload), encoder.crc32c(entry.payload), 0)
                external.extend(entry.payload)
                indexed.append(replace(entry, payload=descriptor))
            else:
                indexed.append(entry)
        cls.indexed.write_bytes(encoder.encode(indexed))
        cls.source_data.write_bytes(external)
        budget_entries = [encoder.Entry(b"/", encoder.DIRECTORY, mode=0o755)]
        budget_entries += [encoder.Entry(f"/file-{i:04}".encode(), encoder.REGULAR) for i in range(3500)]
        cls.budget_package = work / "budget.pak"
        cls.budget_package.write_bytes(encoder.encode(budget_entries))
        cls.binary = work / "build-adapter"
        core = ROOT / "OpenXJ380/driver/fs/ext4"
        units = ["native.cpp", "journal.cpp", "write.cpp", "directory_index.cpp", "directory_hash.cpp",
                 "mapping.cpp", "orphan.cpp", "xattr.cpp", "attributes.cpp", "namespace.cpp", "format.cpp"]
        command = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-pthread",
                   "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                   str(ROOT / "tests/ext4_build_adapter_harness.cpp"),
                   str(ROOT / "OpenXJ380/kernel/task/mutex.cpp"),
                   str(ROOT / "OpenXJ380/kernel/installer/package.cpp"),
                   str(ROOT / "OpenXJ380/kernel/installer/ext4_import.cpp"),
                   *(str(core / name) for name in units), "-o", str(cls.binary)]
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def scenario(self, name):
        environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                           UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        package = self.budget_package if name.endswith("budget") else self.package
        arguments = [str(self.binary), name, str(package)]
        if "stream" in name:
            arguments = [str(self.binary), name, str(self.indexed), str(self.source_data)]
        result = subprocess.run(arguments, capture_output=True, text=True,
                                env=environment, timeout=40)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS actual build adapter", result.stdout)

    def test_success_metadata_links_and_reference_lease_release(self):
        self.scenario("success")

    def test_indexed_node_and_window_keep_source_context_published_and_poison_on_source_error(self):
        for mode in ("stream_success", "window_stream_success", "stream_fault", "window_stream_fault"):
            with self.subTest(mode=mode):
                self.scenario(mode)

    def test_invalid_package_permissions_geometry_and_identity_zero_io(self):
        self.scenario("reject")

    def test_resource_failure_and_refcount_overflow_zero_io(self):
        self.scenario("allocation")

    def test_budget_and_unknown_durability_rejected_before_format(self):
        self.scenario("budget")
        self.scenario("unknown_flush")

    def test_whole_slice_conflicts_and_disjoint_partition(self):
        self.scenario("conflicts")

    def test_backend_errors_quarantine_every_session_and_prevent_retry(self):
        for mode in ("format_io", "import_read", "import_flush"):
            with self.subTest(mode=mode):
                self.scenario(mode)

    def test_quiescent_abandonment_retains_workspace_and_extent(self):
        for mode in ("abandon_before_ticket", "abandon_live_ticket"):
            with self.subTest(mode=mode):
                self.scenario(mode)

    def test_borrowed_whole_device_window_build_keeps_parent_and_all_other_bytes(self):
        self.scenario("window_success")

    def test_window_identity_authority_permissions_and_geometry_zero_io(self):
        self.scenario("window_reject")
        self.scenario("window_budget")
        self.scenario("window_unknown_flush")

    def test_window_resource_failures_do_not_release_or_poison_parent(self):
        self.scenario("window_allocation")

    def test_window_first_backend_error_keeps_parent_and_all_workspaces(self):
        for mode in ("window_format_io", "window_import_read", "window_import_flush"):
            with self.subTest(mode=mode):
                self.scenario(mode)

    def test_window_callbacks_reauthenticate_and_refuse_out_of_range_before_io(self):
        for mode in ("window_read_overflow", "window_write_overrun", "window_descriptor_overflow",
                     "window_wrong_owner", "window_reused_tid", "window_stale_node", "window_changed_sector",
                     "window_poisoned"):
            with self.subTest(mode=mode):
                self.scenario(mode)

    def test_window_quiescent_abandonment_quarantines_parent_including_reused_tcb(self):
        for mode in ("window_abandon_before_ticket", "window_abandon_live_ticket"):
            with self.subTest(mode=mode):
                self.scenario(mode)


if __name__ == "__main__":
    unittest.main()
