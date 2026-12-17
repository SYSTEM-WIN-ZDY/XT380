# SPDX-License-Identifier: Apache-2.0
"""Production cache refresh must scale with changed inodes and retain alias identity."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Ext4CacheRefreshTests(unittest.TestCase):
    def test_changed_inode_io_budget_aliases_and_orphan_retirement(self):
        source = (ROOT / "OpenXJ380/driver/fs/ext4/ext4.cpp").read_text()
        start = source.index("static int refresh(Mount *mount, uint32_t first, uint32_t second,")
        end = source.index("static int mutation_result(", start)
        declaration = source.index("static int refresh(")
        prototype = source[declaration:source.index(";", declaration) + 1]
        with tempfile.TemporaryDirectory(prefix="xj380-ext4-cache-") as directory:
            work = Path(directory)
            node = source[source.index("struct Mount;"):source.index("struct CompatibilityWriter")]
            buckets = source[source.index("static constexpr unsigned kHandleBuckets"):source.index("struct Mount\n{")]
            (work / "ext4_cache_types.inc").write_text(node + buckets)
            lookup = source[source.index("static Node *&handle_bucket("):source.index("static const xjext4::Volume &view(")]
            lifetime = source[source.index("static Node *attach("):source.index("static void destroy(")]
            (work / "ext4_cache_refresh_production.inc").write_text(
                lookup + lifetime + prototype + "\n" + source[start:end])
            binary = work / "cache"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-I", str(work),
                            str(ROOT / "tests/ext4_cache_refresh_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
