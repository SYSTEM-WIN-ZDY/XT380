# SPDX-License-Identifier: Apache-2.0
"""Check the large-fixture crash oracle without large mkfs or native code."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from ext4_sparse_image import apply_overlay, clone_sparse, sparse_fingerprint


ROOT = Path(__file__).resolve().parents[1]


class SparseDeviceTests(unittest.TestCase):
    def test_oracle_persistence_isolation_bounded_copy_and_large_host_offsets(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-sparse-oracle-") as temporary:
            work = Path(temporary)
            source = work / "source.img"
            with source.open("xb") as stream:
                stream.truncate(8 * 1024 * 1024 * 1024)
                stream.seek(0)
                stream.write(b"\x11" * 4096)
                stream.seek(4096)
                stream.write(b"\x22" * 4096)
            before = sparse_fingerprint(source, 1024 * 1024)
            binary = work / "oracle"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            str(ROOT / "tests/ext4_sparse_device_harness.cpp"), "-o", str(binary)], check=True)
            result = subprocess.run([str(binary), str(source), str(work)], capture_output=True, text=True,
                                    timeout=30, check=True,
                                    env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                         "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
            self.assertIn("failed-write isolation", result.stdout)
            for model in range(7):
                materialized = work / f"model-{model}.img"
                apply_overlay(source, materialized, work / f"model-{model}.delta", 1024 * 1024)
                with materialized.open("rb") as stream:
                    first = stream.read(1)
                    stream.seek(100)
                    second = stream.read(1)
                self.assertEqual(first, b"\x77" if model in (1, 5, 6) else b"\x11")
                self.assertEqual(second, b"\x99" if model == 3 else b"\x11")
                self.assertLess(materialized.stat().st_blocks * 512, 1024 * 1024)
            output = work / "host-offset-64bit.img"
            apply_overlay(source, output, work / "host-offset-64bit.delta", 1024 * 1024)
            with output.open("rb") as stream:
                stream.seek((1 << 32) + 4096)
                self.assertEqual(stream.read(2), b"\xAB\x00")
            after = sparse_fingerprint(source, 1024 * 1024)
            for field in ("logical_bytes", "nonzero_page_fingerprint", "mtime_ns", "ctime_ns"):
                self.assertEqual(after[field], before[field])
            with self.assertRaises(ValueError):
                clone_sparse(source, work / "over-budget.img", budget=1)
            self.assertFalse((work / "over-budget.img").exists())
            with self.assertRaises(FileExistsError):
                clone_sparse(source, source)


if __name__ == "__main__":
    unittest.main()
