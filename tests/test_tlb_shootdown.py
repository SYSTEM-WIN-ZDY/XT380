# SPDX-License-Identifier: Apache-2.0
"""Run the kernel TLB mailbox protocol with simulated APIC and CPU state."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class TlbShootdownTests(unittest.TestCase):
    def test_local_batched_and_concurrent_shootdowns(self):
        source = (ROOT / "OpenXJ380/kernel/memory/tlb.cpp").read_text()
        # Keep the send, service, ICR polling and acknowledgement loops intact.
        # The harness supplies only the CPU/IRQ primitives and kernel dependencies.
        source = re.sub(r"^#include .*?$", "", source, flags=re.MULTILINE)
        for name in ("tlb_mask_interrupts", "tlb_restore_interrupts", "tlb_pause"):
            source, count = re.subn(r"^static \w+ " + name + r"\([^)]*\)\s*\{.*?^\}", "", source,
                                    flags=re.MULTILINE | re.DOTALL)
            self.assertEqual(count, 1, name)
        self.assertNotRegex(source, r"\b(?:asm|__asm__)\b")
        with tempfile.TemporaryDirectory(prefix="xj380-tlb-shootdown-") as directory:
            work = Path(directory)
            (work / "tlb_production.inc").write_text(source)
            binary = work / "shootdown"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-pthread", "-O1", "-g",
                            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-omit-frame-pointer", "-I", str(work), str(ROOT / "tests/tlb_shootdown_harness.cpp"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
