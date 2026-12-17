"""Verify bounded Grid parsing and computed-style/cascade behavior."""

from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from browser_host_build import ROOT, build_litehtml, include_flags, parser_link_flags, sanitizer_flags


class BrowserGridParserTests(unittest.TestCase):
    def test_grid_grammar_computed_units_and_deferred_shorthands(self):
        with tempfile.TemporaryDirectory(prefix="xj380-grid-parser-") as directory:
            work = Path(directory)
            objects = build_litehtml(work / "litehtml")
            binary = work / "grid-parser"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-fno-pie", "-no-pie",
                            *sanitizer_flags(), *include_flags(),
                            str(ROOT / "tests/browser_grid_parser_harness.cpp"), *map(str, objects),
                            *parser_link_flags(), "-o", str(binary)], check=True, timeout=90)
            subprocess.run([str(binary)], check=True, timeout=30, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
