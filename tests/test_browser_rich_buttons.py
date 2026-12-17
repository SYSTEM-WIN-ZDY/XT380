"""Regression checks against the actual browser application and hosted engine."""

from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from browser_host_build import ROOT, build_litehtml, build_quickjs, include_flags, parser_link_flags, sanitizer_flags


class BrowserRichButtonTests(unittest.TestCase):
    def test_composite_button_layout_and_native_activation(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-buttons-") as directory:
            work = Path(directory)
            objects = build_litehtml(work / "objects") + build_quickjs(work / "js")
            executable = work / "browser_rich_buttons_harness"
            command = [os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-pthread",
                       "-fno-pie", "-no-pie", "-ffunction-sections", "-fdata-sections"]
            command += sanitizer_flags() + include_flags()
            command += [str(ROOT / "tests/browser_rich_buttons_harness.cpp"),
                        str(ROOT / "user/browser/browser_inline_svg.cpp"), *(str(path) for path in objects)]
            command += [str(ROOT / "user/browser/browser_gradients.cpp")]
            command += parser_link_flags() + ["-Wl,--gc-sections", "-o", str(executable)]
            build = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            run = subprocess.run([str(executable)], env=environment, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
