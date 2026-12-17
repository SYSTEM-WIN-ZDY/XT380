"""Exercise the real freestanding text wrappers against the syscall boundary."""

from pathlib import Path
import os
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class TextRuntimeTests(unittest.TestCase):
    def test_kernel_and_user_contracts_match(self):
        self.assertEqual((ROOT / "include/xtext.h").read_bytes(),
                         (ROOT / "user/xapi/include/xtext.h").read_bytes())

    def test_metrics_signed_coordinates_anchors_and_color(self):
        with tempfile.TemporaryDirectory(prefix="xj380-text-runtime-") as directory:
            executable = Path(directory) / "xtext_runtime"
            command = [os.environ.get("CXX", "g++"), "-std=c++11", "-ffreestanding", "-fno-builtin",
                       "-nostdinc", "-I" + str(ROOT / "user/xapi/include"),
                       str(ROOT / "user/xapi/xtext.cpp"), str(ROOT / "tests/xtext_runtime_harness.cpp"),
                       "-o", str(executable)]
            build = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, "wrapper check failed at line " + str(run.returncode))


if __name__ == "__main__":
    unittest.main()
