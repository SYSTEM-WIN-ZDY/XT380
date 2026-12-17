# SPDX-License-Identifier: Apache-2.0
"""Exercise the real cooperative HTTP client against fragmented scripted peers."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def prepare_sdk(work):
    for name in ("xnet.h", "xnet_dns.h", "xtls.h", "xhttp.h", "xnet_runtime.h", "xauth.h"):
        path = work / "include" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes((ROOT / "user/xapi/include" / name).read_bytes())
    for name, standard in (("errno.h", "cerrno"), ("stdlib.h", "cstdlib"), ("string.h", "cstring"), ("time.h", "ctime")):
        (work / "include" / name).write_text(f'#pragma once\n#include <{standard}>\n')
    (work / "include/net").mkdir()
    (work / "include/net/xnet_address.h").write_bytes((ROOT / "include/net/xnet_address.h").read_bytes())
    (work / "include/libsys.h").write_text('''#pragma once
#include <stdint.h>
#define SYS_READ 0
#define SYS_OPEN 2
#define SYS_CLOSE 3
#define SYS_SCHED_YIELD 24
#define XAPI_SLEEP 7430
#define SYS_GETPID 39
extern "C" uint64_t enter_syscall(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t);
''')
    (work / "include/xtuiapi.h").write_text('#pragma once\n#include <stdint.h>\n#include "libsys.h"\n#include "xauth.h"\nusing UINT64 = uint64_t;\nusing WSTR = char *;\n#define XAPI_AUTH_BEGIN 7506\n#define XAPI_AUTH_FINISH 7507\n#define XAPI_ACCOUNT_INFO 7508\n')
    (work / "network").mkdir(exist_ok=True)
    for path in (ROOT / "user/xapi/network").glob("*"):
        if path.is_file():
            (work / "network" / path.name).write_bytes(path.read_bytes())


class XHttpTests(unittest.TestCase):
    def test_opt_in_connection_pool(self):
        with tempfile.TemporaryDirectory(prefix="xj380-xhttp-pool-") as directory:
            work = Path(directory)
            prepare_sdk(work)
            binary = work / "pool-test"
            subprocess.run(["g++", "-std=c++11", "-Wall", "-Wextra", "-Werror", "-g", "-O1", "-pthread",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-Wl,--wrap=clock_gettime", "-idirafter", str(work / "include"),
                            str(work / "network/support.cpp"), str(work / "network/xhttp.cpp"),
                            str(ROOT / "tests/xhttp_pool_harness.cpp"), "-o", str(binary)], check=True, timeout=90)
            subprocess.run([str(binary)], check=True, timeout=40,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})

    def test_protocol_state_and_lifetime(self):
        with tempfile.TemporaryDirectory(prefix="xj380-xhttp-") as directory:
            work = Path(directory)
            prepare_sdk(work)
            binary = work / "http-test"
            subprocess.run(["g++", "-std=c++11", "-Wall", "-Wextra", "-Werror", "-g", "-O1", "-pthread",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-idirafter", str(work / "include"), str(work / "network/support.cpp"),
                            str(work / "network/xhttp.cpp"), str(ROOT / "tests/xhttp_harness.cpp"),
                            "-o", str(binary)], check=True, timeout=90)
            subprocess.run([str(binary)], check=True, timeout=40,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})

    def test_public_c_abi(self):
        for name in ("xtls.h", "xhttp.h", "xnet_runtime.h", "xauth.h"):
            expected = (ROOT / "user/xapi/include" / name).read_bytes()
            for base in ("include", "OpenXJ380/include", "OpenXJ380/user/xapi/include"):
                self.assertEqual(expected, (ROOT / base / name).read_bytes())
        with tempfile.TemporaryDirectory(prefix="xj380-xhttp-abi-") as directory:
            source = Path(directory) / "abi.c"
            source.write_text('''#include "xtls.h"
#include "xhttp.h"
_Static_assert(sizeof(XTlsConnectDesc) == 80, "tls descriptor");
_Static_assert(sizeof(XTlsPeerInfo) == 440, "tls peer information");
_Static_assert(sizeof(XHttpHeader) == 16, "header");
_Static_assert(sizeof(XHttpRequestDesc) == 120, "request descriptor");
_Static_assert(__builtin_offsetof(XHttpRequestDesc, flags) == 60, "request flag offset");
_Static_assert(__builtin_offsetof(XHttpRequestDesc, reserved) == 60, "legacy reserved offset");
_Static_assert(sizeof(XHttpResponseInfo) == 4152, "response");
''')
            subprocess.run(["cc", "-std=c11", "-ffreestanding", "-nostdinc", "-fsyntax-only",
                            "-I", str(ROOT / "user/xapi/include"), str(source)], check=True)


if __name__ == "__main__":
    unittest.main()
