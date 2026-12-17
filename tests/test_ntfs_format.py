# SPDX-License-Identifier: Apache-2.0
"""Original native formatter checked by separate NTFS tools on temporary files."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class NtfsFormatTests(unittest.TestCase):
    def test_native_format_external_read_write_and_failures(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ required")
        with tempfile.TemporaryDirectory(prefix="xj380-native-ntfs-format-") as temporary:
            work = Path(temporary)
            core = ROOT / "OpenXJ380/driver/fs/ntfs"
            binary = work / "format"
            flags = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
            subprocess.run([*flags, str(core / "mkfs.cpp"), str(core / "native.cpp"), str(core / "names.cpp"),
                            str(ROOT / "tests/ntfs_format_harness.cpp"), "-o", str(binary)], check=True)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1")
            for mib in (32, 64, 257):
                with self.subTest(mib=mib):
                    image = work / f"volume-{mib}.img"
                    result = subprocess.run([str(binary), "format", str(image), str(mib)], check=True,
                                            capture_output=True, text=True, env=environment)
                    self.assertIn("native volume mount passed", result.stdout)
                    requests = int(re.search(r"requests=(\d+)", result.stdout)[1])
                    for tool, arguments in (("ntfsfix", ["-n"]), ("ntfsinfo", ["-m"]), ("ntfsls", ["-f", "-l"])):
                        if shutil.which(tool):
                            checked = subprocess.run([tool, *arguments, str(image)], capture_output=True, text=True)
                            self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)
                    if mib == 64 and shutil.which("ntfscp") and shutil.which("ntfscat"):
                        data = b"independent NTFS metadata allocation and payload round trip\n" * 333
                        source = work / "hello.bin"
                        source.write_bytes(data)
                        result = subprocess.run(["ntfscp", str(image), str(source), "/hello.bin"], capture_output=True)
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                        result = subprocess.run(["ntfscat", str(image), "/hello.bin"], check=True, capture_output=True)
                        self.assertEqual(result.stdout, data)
                        subprocess.run([str(binary), "read", str(image), str(mib)], check=True, env=environment,
                                       capture_output=True)
                        for failure in range(1, requests + 1):
                            result = subprocess.run([str(binary), "fault", str(work / "fault.img"), str(mib), str(failure)],
                                                    capture_output=True, env=environment)
                            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
