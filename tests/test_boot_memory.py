# SPDX-License-Identifier: Apache-2.0
"""Run actual boot map/frame/bitmap bodies with allocation-free host platform seams."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
PROVIDER = ROOT / "OpenXJ380"


def without_includes(path):
    return re.sub(r"^#include[^\n]*\n", "", path.read_text(), flags=re.MULTILINE)


class BootMemoryTests(unittest.TestCase):
    def test_production_map_frame_and_bitmap(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-boot-memory-") as temporary:
            work = Path(temporary)
            (work / "mm").mkdir()
            header = (PROVIDER / "include/mm/boot_memory.h").read_bytes()
            self.assertEqual(header, (ROOT / "include/mm/boot_memory.h").read_bytes())
            (work / "mm/boot_memory.h").write_bytes(header)
            for name in ("memory", "bitmap", "frame"):
                (work / f"{name}_types.inc").write_text(without_includes(PROVIDER / f"include/mm/{name}.h"))
            for name in ("bitmap", "frame"):
                source = without_includes(PROVIDER / f"kernel/memory/{name}.cpp")
                # Only replace the terminal privileged instruction. Validation,
                # bitmap placement, allocation, and buddy publication stay exact.
                source = source.replace('for (;;) asm volatile("cli; hlt" ::: "memory");', 'throw FrameHalt{};')
                (work / f"{name}_production.inc").write_text(source)
            binary = work / "boot-memory"
            subprocess.run([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-variable", "-g", "-O1",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                str(ROOT / "tests/boot_memory_harness.cpp"), str(PROVIDER / "kernel/memory/boot_memory.cpp"),
                "-o", str(binary),
            ], check=True)
            # This workspace can run under ptrace; LeakSanitizer cannot enumerate
            # threads there. Address and undefined-behavior checks remain enabled.
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1")
            subprocess.run([str(binary)], check=True, env=environment, timeout=30)


if __name__ == "__main__":
    unittest.main()
