# SPDX-License-Identifier: Apache-2.0
"""Exercise endpoint creation before lwIP initialization and across link changes."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from test_file_io_scope import function

ROOT = Path(__file__).resolve().parents[1]


class SocketReadinessTests(unittest.TestCase):
    def test_create_requires_initialized_stack_but_never_waits_for_link(self):
        source = (ROOT / "OpenXJ380/kmod/netserver/netserver.cpp").read_text()
        start = source.index("typedef struct xj380_lwip_socket {")
        end = source.index("} xj380_lwip_socket_t;", start) + len("} xj380_lwip_socket_t;")
        production = [source[start:end], function(source, "static int xj380_provider_create("),
                      function(source, "static int xj380_provider_close(")]
        with tempfile.TemporaryDirectory(prefix="xj380-socket-ready-") as temporary:
            work = Path(temporary)
            (work / "production.inc").write_text("\n".join(production))
            harness = ROOT / "tests/socket_readiness_harness.cpp"
            binary = work / "ready"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(harness), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
