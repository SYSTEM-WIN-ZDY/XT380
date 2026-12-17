# SPDX-License-Identifier: Apache-2.0
"""Exercise production HPET snapshots with independently advancing word reads."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    body = source.index("{", start)
    depth = 1
    end = body + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


class HpetCounterTests(unittest.TestCase):
    def test_production_nanotime_wrap_and_concurrent_readers(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-hpet-counter-") as temporary:
            work = Path(temporary)
            source = (ROOT / "OpenXJ380/kernel/intr/hpet.cpp").read_text()
            functions = function(source, "static uint64_t hpet_read_counter()")
            # Substitute only volatile MMIO loads. The retry/composition and
            # nanoTime conversion/null handling remain the production bodies.
            functions = functions.replace("counter[0]", "read_counter_word(0)")
            functions = functions.replace("counter[1]", "read_counter_word(1)")
            functions += function(source, "static uint64_t read_hpet_time()").replace(
                "static uint64_t read_hpet_time()", "uint64_t nanoTime()")
            (work / "hpet_production_functions.inc").write_text(functions)
            (work / "apic").mkdir()
            (work / "apic/hpet.h").write_text(
                '#include "' + str(ROOT / "OpenXJ380/include/apic/hpet.h") + '"\n')
            harness = (ROOT / "tests/hpet_counter_harness.cpp").read_text()
            harness = harness.replace("AHCI_DEADLINE_SOURCE", str(ROOT / "OpenXJ380/driver/ahci/deadline.h"))
            (work / "harness.cpp").write_text(harness)
            binary = work / "harness"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-variable",
                            "-g", "-O1", "-pthread", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-I", str(work), str(work / "harness.cpp"), "-o", str(binary)],
                           check=True)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1")
            subprocess.run([str(binary)], check=True, env=environment, timeout=15)


if __name__ == "__main__":
    unittest.main()
