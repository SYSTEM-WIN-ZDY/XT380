# SPDX-License-Identifier: Apache-2.0
"""Build the guest probes and check the exact Linux ELF on the host."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

if __package__:
    from .fd_offsets import build_probe
else:
    from fd_offsets import build_probe

HERE = Path(__file__).resolve().parent
CASES = ("pathname", "rights", "pipe_poll", "locks", "noreplace", "kuser", "gs", "signals")
MINGW_CC = os.environ.get("MINGW_CC", "x86_64-w64-mingw32-gcc")
MINGW_OBJDUMP = os.environ.get("MINGW_OBJDUMP", "x86_64-w64-mingw32-objdump")


def build_probes(directory: Path) -> tuple[Path, Path]:
    directory.mkdir(parents=True, exist_ok=True)
    linux = directory / "wine-abi"
    windows = directory / "hello.exe"
    build_probe(HERE / "wine_abi.c", linux)
    subprocess.run([MINGW_CC,
                    "-std=c11", "-Os", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fno-stack-protector",
                    "-nostdlib", "-Wl,--no-insert-timestamp,--entry=wine_hello,--subsystem,console",
                    str(HERE / "wine_hello.c"), "-lkernel32", "-o", str(windows)], check=True, timeout=60)
    return linux, windows


class WineAbiTests(unittest.TestCase):
    def test_linux_abi(self):
        with tempfile.TemporaryDirectory(prefix="wine-probes-") as tmp:
            linux = Path(tmp) / "wine-abi"
            build_probe(HERE / "wine_abi.c", linux)
            self.assertEqual(linux.read_bytes()[:8], b"\x7fELF\x02\x01\x01\x03")
            run = subprocess.run([linux], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertEqual(run.stdout.splitlines(), [f"WINE_ABI_PASS {case}" for case in CASES] +
                             ["WINE_ABI_DONE failed=0"])

    @unittest.skipUnless(shutil.which(MINGW_CC) and shutil.which(MINGW_OBJDUMP), "requires MinGW-w64")
    def test_windows_imports(self):
        with tempfile.TemporaryDirectory(prefix="wine-probes-") as tmp:
            _, windows = build_probes(Path(tmp))
            pe = subprocess.check_output([MINGW_OBJDUMP, "-p", windows], text=True, env={**os.environ, "LC_ALL": "C"})
            self.assertIn("pei-x86-64", pe)
            self.assertIn("PE32+", pe)
            self.assertIn("Windows CUI", pe)
            self.assertEqual(re.findall(r"DLL Name:\s*(\S+)", pe), ["KERNEL32.dll"])
            for api in ("GetCurrentProcessId", "GetStdHandle", "WriteFile", "ExitProcess"):
                self.assertIn(api, pe)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--build":
        build_probes(Path(sys.argv[2]))
    else:
        unittest.main()
