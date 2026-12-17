"""Compare the browser's actual isolated math adapter with the host libm."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class BrowserJsMathTests(unittest.TestCase):
    def test_native_double_abi_accuracy_and_bounded_runtime(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-js-math-") as directory:
            work = Path(directory)
            flags = ["-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin", "-fno-stack-protector",
                     "-ffp-contract=off", "-fno-strict-aliasing", "-fsanitize=address,undefined",
                     "-fno-omit-frame-pointer", "-fno-pie"]
            subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", *flags, "-c",
                            str(ROOT / "user/browser/browser_js_math.c"), "-o", str(work / "math.o")],
                           check=True, timeout=60)
            # The production dependency closure must not silently call the
            # host's libm (or any OS function). Sanitizer references are expected.
            undefined = subprocess.run(["nm", "-u", str(work / "math.o")], capture_output=True, text=True, check=True)
            for line in undefined.stdout.splitlines():
                symbol = line.split()[-1]
                self.assertTrue(symbol.startswith(("__asan_", "__ubsan_")), undefined.stdout)
            executable = work / "math"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", *flags, "-no-pie",
                            str(ROOT / "tests/browser_js_math_harness.cpp"), str(work / "math.o"),
                            "-lm", "-o", str(executable)], check=True, timeout=60)
            result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=20, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1",
            })
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("production math/libm comparison: PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
