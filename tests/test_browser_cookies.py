"""Cookie scope, expiry and cross-site behavior of the browser's actual jar."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class BrowserCookieTests(unittest.TestCase):
    def test_cookie_scope_and_expiry(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-cookies-") as directory:
            binary = Path(directory) / "cookies"
            subprocess.run([
                "g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                str(ROOT / "tests/browser_cookies_harness.cpp"), "-o", str(binary),
            ], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=20, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1",
            })


if __name__ == "__main__":
    unittest.main()
