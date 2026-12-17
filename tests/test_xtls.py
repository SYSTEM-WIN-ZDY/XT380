# SPDX-License-Identifier: Apache-2.0
"""Real vendored TLS engine and production SDK against loopback-only peers."""
import ast
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_xhttp import ROOT, prepare_sdk
from xnet_local_peers import LocalPeers


class XTlsTests(unittest.TestCase):
    def test_verified_tls_and_http(self):
        with tempfile.TemporaryDirectory(prefix="xj380-xtls-") as directory:
            work = Path(directory)
            prepare_sdk(work)
            (work / "mbed").mkdir()
            (work / "mbed/threading_alt.h").write_bytes((ROOT / "user/include/mbed_compat/threading_alt.h").read_bytes())
            (work / "xcrypto_random.cpp").write_bytes((ROOT / "user/xapi/xcrypto_random.cpp").read_bytes())
            profile = ROOT / "user/include/mbed_compat/xj380_mbedtls_user_config.h"
            flags = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie",
                     "-I", str(work / "mbed"), "-I", str(ROOT / "third_party/mbedtls-src/include"),
                     f'-DMBEDTLS_USER_CONFIG_FILE="{profile}"', "-idirafter", str(work / "include")]
            tree = ast.parse((ROOT / "tools/gen_ninja.py").read_text())
            sources = next(ast.literal_eval(node.value) for node in ast.walk(tree)
                           if isinstance(node, ast.Assign) and any(isinstance(t, ast.Name) and t.id == "mbedtls_sources"
                                                                  for t in node.targets))

            def compile_c(name):
                output = work / (name + ".o")
                subprocess.run(["cc", "-std=c11", *flags, "-c", str(ROOT / "third_party/mbedtls-src/library" / name),
                                "-o", str(output)], check=True, timeout=90)
                return output

            with ThreadPoolExecutor(max_workers=4) as workers:
                objects = list(workers.map(compile_c, sources))
            for source in [*sorted((work / "network").glob("*.cpp")), work / "xcrypto_random.cpp",
                           ROOT / "tests/xtls_host_harness.cpp"]:
                output = work / (source.stem + ".o")
                extra = []
                if source.name == "xcrypto_random.cpp": extra = ["-Dxapi_secure_random=xapi_test_hardware_random"]
                elif source.name != "xtls_host_harness.cpp": extra = ["-Dclock_gettime=xapi_test_clock_gettime"]
                subprocess.run(["g++", "-std=c++11", "-Wall", "-Wextra", "-Werror", "-pthread", *flags, *extra,
                                "-c", str(source), "-o", str(output)], check=True, timeout=90)
                objects.append(output)
            binary = work / "tls-test"
            subprocess.run(["g++", "-no-pie", "-pthread", "-fsanitize=address,undefined", *map(str, objects),
                            "-o", str(binary)], check=True, timeout=90)
            for ipv6 in (False, True):
                with self.subTest(ipv6=ipv6):
                    peers = LocalPeers(work, ipv6=ipv6)
                    try:
                        subprocess.run([str(binary), str(work / "ca.pem"),
                                        *[str(peers.ports[k]) for k in ("trusted", "tls12", "expired", "future", "untrusted", "plain", "drop")],
                                        str(int(ipv6))], check=True, timeout=90, env={**os.environ,
                                       "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                       "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
                        self.assertFalse(peers.errors)
                        self.assertGreaterEqual(len(peers.requests), 20)
                    finally:
                        peers.close()



if __name__ == "__main__":
    unittest.main()
