# SPDX-License-Identifier: Apache-2.0
"""Exercise ext4's production namespace/ownership policy at its platform boundaries."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Ext4AttributePolicyTests(unittest.TestCase):
    def test_namespace_filter_and_owner_recheck_under_operation_guard(self):
        source = (ROOT / "OpenXJ380/driver/fs/ext4/ext4.cpp").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-ext4-policy-") as directory:
            work = Path(directory)
            for name, start, end in (
                ("ext4_guard_production.inc", "class Guard\n", "static int failure("),
                ("ext4_attribute_policy_production.inc", "static bool privileged_attributes()", "static int poll_node("),
                ("ext4_metadata_policy_production.inc", "enum AttributePolicy", "int ext4fs_sync_all()"),
            ):
                (work / name).write_text(source[source.index(start):source.index(end)])
            binary = work / "policy"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/ext4_attribute_policy_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
