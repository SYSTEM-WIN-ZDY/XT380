# SPDX-License-Identifier: Apache-2.0
"""Compile actual legacy consumer bodies and prove rejection precedes effects."""
import os
import importlib.util
from pathlib import Path
import shutil
import subprocess
import tempfile
import sys
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]


class InstallerPackageConsumersTests(unittest.TestCase):
    def test_legacy_encoder_rejects_fat32_size_before_reading(self):
        spec = importlib.util.spec_from_file_location("fat32_package_profile", ROOT / "tools/make_pak.py")
        encoder = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = encoder
        spec.loader.exec_module(encoder)
        with tempfile.TemporaryDirectory(prefix="xj380-package-fat32-size-") as temporary:
            stage = Path(temporary) / "stage"
            stage.mkdir()
            with (stage / "too-large").open("wb") as stream:
                stream.truncate(1 << 32)
            with mock.patch.object(encoder.os, "open", side_effect=AssertionError("payload was opened")):
                with self.assertRaises(ValueError):
                    encoder.collect(stage, "pak1")

        class OversizePayload:
            def __len__(self):
                return 1 << 32

        with self.assertRaises(ValueError):
            encoder.encode_legacy([encoder.Entry(b"/file", encoder.REGULAR, OversizePayload())])

    def test_full_validation_before_root_copy_precheck_or_repair(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        mode = (ROOT / "OpenXJ380/kernel/installer_mode.cpp").read_text()
        target = (ROOT / "special/xinstaller.cpp").read_text()

        def section(source, start, end):
            first = source.index(start)
            return source[first:source.index(end, first)]

        with tempfile.TemporaryDirectory(prefix="xj380-package-consumers-") as work:
            work = Path(work)
            (work / "installer").mkdir()
            shutil.copyfile(ROOT / "OpenXJ380/include/installer/package.h", work / "installer/package.h")
            shutil.copyfile(ROOT / "OpenXJ380/include/installer_protocol.h", work / "installer_protocol.h")
            (work / "validation.inc").write_text(section(
                mode, "int installer_validate_legacy_pak(", "bool installer_boot_active("))
            (work / "root_consumer.inc").write_text(section(
                mode, "int installer_prepare_root(", "bool installer_root_is_tmpfs_ready("))
            (work / "space_consumer.inc").write_text(section(
                target, "static uint64_t installer_align_up_u64(", "static int installer_payload_required_space("))
            (work / "repair_consumer.inc").write_text(section(
                target, "static int installer_copy_payload_file_by_rel(", "static const uint8_t *installer_payload_virt("))
            binary = work / "consumers"
            command = ["clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                       "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                       str(ROOT / "OpenXJ380/kernel/installer/package.cpp"),
                       str(ROOT / "tests/installer_package_consumers_harness.cpp"), "-o", str(binary)]
            result = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            result = subprocess.run([str(binary)], capture_output=True, text=True, env=environment, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("consumer validation scenarios passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
