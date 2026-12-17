"""Exercise real litehtml/Gumbo destruction, copied DOM data and unwind paths."""

from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from browser_host_build import ROOT, build_litehtml, include_flags, parser_link_flags, sanitizer_flags


class BrowserParserTests(unittest.TestCase):
    def test_parser_ownership_and_document_lifetimes(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-parser-") as directory:
            work = Path(directory)
            objects = build_litehtml(work / "objects")
            executable = work / "browser_parser_harness"
            command = [os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-fno-pie", "-no-pie"]
            command += sanitizer_flags() + include_flags()
            command += [str(ROOT / "tests/browser_parser_harness.cpp"), *(str(path) for path in objects)]
            command += parser_link_flags() + ["-o", str(executable)]
            build = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            # The desktop sandbox uses ptrace, which LeakSanitizer cannot run
            # under. Parser allocation counts assert exact leak freedom; ASan
            # and UBSan still check invalid frees and use-after-free accesses.
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            result = subprocess.run([str(executable)], env=environment, capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
