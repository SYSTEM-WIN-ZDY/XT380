# SPDX-License-Identifier: Apache-2.0
"""Link extracted actual legacy entry bodies with the real shared write policy."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class InstallerEntryGatesTests(unittest.TestCase):
    def test_all_start_aliases_worker_and_rescue_refuse_before_effects(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        source = (ROOT / "special/xinstaller.cpp").read_text()

        def section(start, end):
            offset = source.index(start)
            return source[offset:source.index(end, offset)]

        with tempfile.TemporaryDirectory(prefix="xj380-installer-entry-gates-") as temporary:
            work = Path(temporary)
            (work / "installer").mkdir()
            shutil.copyfile(ROOT / "OpenXJ380/include/installer/session.h", work / "installer/session.h")
            shutil.copyfile(ROOT / "OpenXJ380/include/installer_protocol.h", work / "installer_protocol.h")
            (work / "legacy_policy.inc").write_text(section(
                "static int installer_legacy_write_policy(", "typedef struct {"))
            (work / "worker.inc").write_text(section(
                "static void installer_worker(", "uint64_t do_xapi_InstallerEnumDisks("))
            (work / "start_entries.inc").write_text(section(
                "uint64_t do_xapi_InstallerStart(", "uint64_t do_xapi_InstallerPrecheck("))
            (work / "rescue_entry.inc").write_text(section(
                "static void installer_rescue_add(", "uint64_t do_xapi_InstallerLog("))
            binary = work / "entries"
            result = subprocess.run([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                str(ROOT / "OpenXJ380/kernel/installer/session_policy.cpp"),
                str(ROOT / "tests/installer_entry_gates_harness.cpp"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            result = subprocess.run([str(binary)], env=environment, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("30 actual installer entry gate scenarios passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
