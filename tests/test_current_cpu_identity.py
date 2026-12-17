"""Exercise production CPU identity lookup without hardware or guest GS state."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CurrentCpuIdentityTests(unittest.TestCase):
    def test_cpuid_identity_and_hardware_fallback(self):
        source = (ROOT / "OpenXJ380/kernel/smp/smp.cpp").read_text()
        start = source.index("PROCESSOR_INFO *get_current_cpu()")
        end = source.index("uint64_t get_cpu_num()", start)
        production = source[start:end]
        for unsafe in ("rdgsbase(", "read_gsbase(", "rdmsr(", "wrmsr("):
            self.assertNotIn(unsafe, production)
        with tempfile.TemporaryDirectory(prefix="xj380-current-cpu-") as temporary:
            work = Path(temporary)
            (work / "current_cpu.inc").write_text(production)
            binary = work / "identity"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-g", "-fno-pie", "-no-pie", "-fsanitize=address,undefined", "-I", str(work),
                            str(ROOT / "tests/current_cpu_identity_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
