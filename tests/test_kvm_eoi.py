# SPDX-License-Identifier: Apache-2.0
"""Exercise the kernel KVM feature scan, vCPU registration, and IRQ acknowledgement."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class KvmEoiTests(unittest.TestCase):
    def test_registration_and_acknowledgement(self):
        intr = ROOT / "OpenXJ380/kernel/intr"
        apic = (intr / "apic.cpp").read_text()
        hpet = (intr / "hpet.cpp").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-kvm-eoi-") as folder:
            work = Path(folder)
            (work / "eoi.inc").write_text(
                apic[apic.index("struct alignas(64) KvmEoiSlot"):apic.index("\n}", apic.index("void send_eoi()")) + 2] +
                "\n" +
                hpet[hpet.index("constexpr uint32_t kSystemTime"):hpet.index("constexpr uint8_t  kCrossCpuMonotonic")] +
                hpet[hpet.index("static uint32_t kvm_features()"):hpet.index("static uint64_t hpet_read_counter()")] +
                hpet[hpet.index("void prepare_kvm_cpu("):hpet.index("void start_kvm_clock()")])
            binary = work / "eoi"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-O2", "-fsanitize=address,undefined", "-I", str(work),
                            str(ROOT / "tests/kvm_eoi_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
