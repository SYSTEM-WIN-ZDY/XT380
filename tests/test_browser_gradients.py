"""Real pixel regression for browser software gradients and private native math."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from browser_host_build import ROOT, include_flags, sanitizer_flags


class BrowserGradientsTests(unittest.TestCase):
    def test_pixels_geometry_alpha_and_limits(self):
        with tempfile.TemporaryDirectory(prefix="xj380-gradient-pixels-") as directory:
            work = Path(directory)
            # Only the stop resolver is retained from background.cpp. Its other
            # methods refer to the complete layout engine; vptr metadata would
            # retain their unrelated RTTI even after those methods are removed.
            flags = ["-O1", "-g", "-fno-pie", "-ffunction-sections", "-fdata-sections",
                     *sanitizer_flags(), "-fno-sanitize=vptr"]
            math_object = work / "math.o"
            subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", *flags, "-fno-builtin", "-ffp-contract=off",
                            "-c", str(ROOT / "user/browser/browser_js_math.c"), "-o", str(math_object)],
                           check=True, timeout=90)
            binary = work / "gradients"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", *flags, "-no-pie", *include_flags(),
                            str(ROOT / "tests/browser_gradients_harness.cpp"),
                            str(ROOT / "user/browser/browser_gradients.cpp"),
                            str(ROOT / "third_party/litehtml/src/background.cpp"),
                            str(ROOT / "third_party/litehtml/src/css_length.cpp"),
                            str(math_object), "-Wl,--gc-sections", "-o", str(binary)],
                           check=True, timeout=90)
            subprocess.run([str(binary)], check=True, timeout=30, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
