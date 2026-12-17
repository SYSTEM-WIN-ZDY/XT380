"""Exercise the production resource queue with cooperative native-task scripts."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class BrowserResourcesTests(unittest.TestCase):
    def test_queue_lifecycle_and_scheduling(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-resources-") as directory:
            binary = Path(directory) / "probe"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            str(ROOT / "tests/browser_resources_harness.cpp"), "-o", str(binary)],
                           check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=15, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
