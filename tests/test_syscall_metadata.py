# SPDX-License-Identifier: Apache-2.0
"""Run production metadata FD retention and handlers under host sanitizers."""
import os
import re
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class MetadataFdTests(unittest.TestCase):
    def test_runtime_utimensat_enters_kernel_and_propagates_errors(self):
        source = (ROOT / "user/xapi/posix_fs.cpp").read_text()
        start = source.index('extern "C" int utimensat(')
        body = source[start:source.index('extern "C" int getdents(', start)]
        header = (ROOT / "user/xapi/include/libsys.h").read_text()
        number = re.search(r"^#define SYS_UTIMENSAT\s+280$", header, re.MULTILINE)
        self.assertIsNotNone(number)
        with tempfile.TemporaryDirectory(prefix="xj380-utimens-runtime-") as directory:
            work = Path(directory)
            (work / "utimens_runtime_production.inc").write_text(number.group() + "\n" + body)
            binary = work / "runtime"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-I", str(work),
                            str(ROOT / "tests/utimens_runtime_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_retention_errors_opath_and_concurrent_close(self):
        source = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
        def region(first, last):
            start = source.index(first)
            return source[start:source.index(last, start)]
        pieces = [region("class MetadataFdNode", "sys_(chown,"),
                  region("sys_(fchown,", "sys_(fchownat,"),
                  region("sys_(utimensat,", "sys_(utimes,")]
        with tempfile.TemporaryDirectory(prefix="xj380-metadata-fd-") as directory:
            work = Path(directory)
            (work / "metadata_production.inc").write_text("\n".join(pieces))
            binary = work / "metadata"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/syscall_metadata_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
