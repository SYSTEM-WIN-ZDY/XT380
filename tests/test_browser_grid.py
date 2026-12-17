"""Exercise CSS Grid through the production parser, cascade and layout engine."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from browser_host_build import ROOT, build_litehtml, include_flags, parser_link_flags, sanitizer_flags


class BrowserGridTests(unittest.TestCase):
    def test_grid_geometry_intrinsic_placement_repeat_and_responsive_layout(self):
        with tempfile.TemporaryDirectory(prefix="xj380-grid-") as directory:
            work = Path(directory)
            objects = build_litehtml(work / "objects")
            binary = work / "grid"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-fno-pie", "-no-pie",
                            *sanitizer_flags(), *include_flags(), str(ROOT / "tests/browser_grid_harness.cpp"),
                            *map(str, objects), *parser_link_flags(), "-o", str(binary)], check=True, timeout=90)
            subprocess.run([str(binary)], check=True, timeout=40, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
