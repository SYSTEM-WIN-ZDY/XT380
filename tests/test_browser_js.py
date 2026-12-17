"""Run actual QuickJS and litehtml DOM mutations/events with memory and work limits."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from browser_host_build import ROOT, build_litehtml, build_quickjs, include_flags, parser_link_flags, sanitizer_flags

class BrowserJavaScriptTests(unittest.TestCase):
    def test_engine_dom_events_and_limits(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-js-") as directory:
            work = Path(directory)
            objects = build_litehtml(work / "objects") + build_quickjs(work / "js")
            executable = work / "browser_js_harness"
            command = [os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-fno-pie", "-no-pie"]
            command += sanitizer_flags() + include_flags()
            command += [str(ROOT / "tests/browser_js_harness.cpp"), *(str(path) for path in objects)]
            command += parser_link_flags() + ["-o", str(executable)]
            build = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            run = subprocess.run([str(executable)], env=environment, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

if __name__ == "__main__":
    unittest.main()
