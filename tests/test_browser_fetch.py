"""Run the browser adapter and its real HTTP SDK against scripted transports."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from i18n_test_support import build_i18n_object

from test_xhttp import ROOT, prepare_sdk


class BrowserFetchTests(unittest.TestCase):
    def test_native_http_integration(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-fetch-") as directory:
            work = Path(directory)
            prepare_sdk(work)
            (work / "browser").mkdir()
            (work / "xapi").mkdir()
            (work / "xapi/include").symlink_to(work / "include", target_is_directory=True)
            for name in ("xpermissions.h", "file_access.h", "xnet_manager.h", "xnet_wifi.h"):
                (work / "include" / name).write_bytes((ROOT / "user/xapi/include" / name).read_bytes())
            (work / "include/xposix").mkdir()
            (work / "include/xposix/errno.h").write_text("#pragma once\n#include <cerrno>\n")
            (work / "include/xposix/time.h").write_text("#pragma once\n#include <ctime>\n")
            for name in ("browser_http_bridge.h", "browser_http_bridge.cpp"):
                (work / "browser" / name).write_bytes((ROOT / "user/browser" / name).read_bytes())
            binary = work / "fetch-test"
            subprocess.run([
                "g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-Wl,--wrap=clock_gettime",
                "-idirafter", str(work / "include"),
                str(work / "network/support.cpp"), str(work / "network/xhttp.cpp"),
                str(work / "browser/browser_http_bridge.cpp"),
                str(ROOT / "user/browser/browser_content_encoding.cpp"),
                str(ROOT / "user/xarchive/deflate.cpp"),
                str(ROOT / "user/browser/browser_fetch.cpp"), str(ROOT / "tests/browser_fetch_harness.cpp"),
                str(build_i18n_object(work)),
                "-o", str(binary),
            ], check=True, timeout=90)
            subprocess.run([str(binary)], check=True, timeout=30, env={
                # LeakSanitizer cannot inspect threads in ptrace sandboxes;
                # the fixture also asserts every native handle is reclaimed.
                **os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1",
            })

    def test_freestanding_bridge(self):
        subprocess.run([
            "clang++", "-std=c++11", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fno-builtin",
            "-fno-exceptions", "-nostdinc", "-fsyntax-only",
            "-I", str(ROOT / "user/xapi/include"), "-I", str(ROOT / "user/include"),
            "-I", str(ROOT / "include"), str(ROOT / "user/browser/browser_http_bridge.cpp"),
        ], check=True, timeout=30)


if __name__ == "__main__":
    unittest.main()
