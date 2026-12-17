# SPDX-License-Identifier: Apache-2.0
"""Exercise actual package ownership and PTE walkers with synthetic read-only tables."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
PROVIDER = ROOT / "OpenXJ380"


class InstallerBootProofTests(unittest.TestCase):
    def test_production_memory_and_page_proofs(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-installer-boot-proof-") as temporary:
            work = Path(temporary)
            for relative in ("mm/boot_memory.h", "installer/boot_proof.h", "efi/installer_handoff.h"):
                header = (PROVIDER / "include" / relative).read_bytes()
                self.assertEqual(header, (ROOT / "include" / relative).read_bytes())
                output = work / relative
                output.parent.mkdir(parents=True, exist_ok=True)
                output.write_bytes(header)
            binary = work / "boot-proof"
            subprocess.run([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                str(ROOT / "tests/installer_boot_proof_harness.cpp"),
                str(PROVIDER / "kernel/memory/boot_memory.cpp"),
                str(PROVIDER / "kernel/installer/boot_proof.cpp"), "-o", str(binary),
            ], check=True)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1")
            subprocess.run([str(binary)], check=True, env=environment, timeout=30)


if __name__ == "__main__":
    unittest.main()
