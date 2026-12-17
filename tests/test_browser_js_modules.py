"""Exercise native ES modules without network work inside the VM loader."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from browser_host_build import ROOT, build_litehtml, build_quickjs, include_flags, parser_link_flags, sanitizer_flags


class BrowserJavaScriptModuleTests(unittest.TestCase):
    def test_module_graph_native_promises_metadata_and_lifetime(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-modules-") as directory:
            work = Path(directory)
            objects = build_litehtml(work / "objects") + build_quickjs(work / "js")
            executable = work / "modules"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-fno-pie", "-no-pie",
                            *sanitizer_flags(), *include_flags(),
                            str(ROOT / "tests/browser_js_modules_harness.cpp"), *map(str, objects),
                            *parser_link_flags(), "-o", str(executable)], check=True, timeout=90)
            subprocess.run([str(executable)], check=True, timeout=60, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
