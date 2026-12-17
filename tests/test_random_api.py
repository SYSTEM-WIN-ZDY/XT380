# SPDX-License-Identifier: Apache-2.0
"""Actual getrandom handler and XAPI wrapper: flags, short IO and full wipes."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_block_access import function

ROOT = Path(__file__).resolve().parents[1]


class RandomApiTests(unittest.TestCase):
    def test_kernel_and_sdk(self):
        with tempfile.TemporaryDirectory(prefix="xj380-random-api-") as directory:
            work = Path(directory)
            (work / "include").mkdir()
            (work / "include/errno.h").write_text("#pragma once\n#include <cerrno>\n")
            (work / "include/libsys.h").write_text("#pragma once\n#include <cstdint>\nuint64_t enter_syscall(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t);\n")
            (work / "include/xnet_runtime.h").write_bytes((ROOT / "user/xapi/include/xnet_runtime.h").read_bytes())
            source = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
            (work / "handler.inc").write_text(function(source, "sys_(getrandom,"))
            vfs = (ROOT / "OpenXJ380/driver/fs/vfs/vfs.cpp").read_text()
            (work / "urandom.inc").write_text(function(vfs, "static size_t urandom_read("))
            compat = (ROOT / "user/http_tls_compat.cpp").read_text()
            (work / "compat.inc").write_text(
                function(compat, 'extern "C" int getentropy(').replace("getentropy(", "compat_getentropy(") + "\n" +
                function(compat, 'extern "C" unsigned int arc4random(').replace("arc4random(", "compat_arc4random("))
            (work / "sdk.inc").write_text((ROOT / "user/xapi/xcrypto_random.cpp").read_text())
            executable = work / "api"
            subprocess.run(["clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-I", str(work),
                            str(ROOT / "tests/random_api_harness.cpp"), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_synchronized_copies(self):
        for paths in (
            ("include/rng.h", "OpenXJ380/include/rng.h"),
            ("include/virtio/rng.h", "OpenXJ380/include/virtio/rng.h"),
            ("user/xapi/xcrypto_random.cpp", "OpenXJ380/user/xapi/xcrypto_random.cpp"),
            ("include/xnet_runtime.h", "OpenXJ380/include/xnet_runtime.h",
             "user/xapi/include/xnet_runtime.h", "OpenXJ380/user/xapi/include/xnet_runtime.h"),
        ):
            self.assertEqual(len({(ROOT / path).read_bytes() for path in paths}), 1, paths)


if __name__ == "__main__":
    unittest.main()
