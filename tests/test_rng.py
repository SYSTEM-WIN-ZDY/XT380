# SPDX-License-Identifier: Apache-2.0
"""Production RNG with controlled CPUID, instruction, clock and task boundaries."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_block_access import function


ROOT = Path(__file__).resolve().parents[1]


class RngTests(unittest.TestCase):
    def test_cpuid_hardware_failures_and_public_identifier_fallback(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-rng-") as temporary:
            work = Path(temporary)
            source = (ROOT / "OpenXJ380/kernel/rng.cpp").read_text()
            # Replace only actual machine instructions. CPUID admission,
            # bounded retries, full-buffer wiping and all software RNG code
            # remain the production implementation.
            for signature, replacement in (
                ("static bool try_rdseed64(",
                 "static bool try_rdseed64(uint64_t *value) { return host_rdseed(value); }"),
                ("static bool try_rdrand64(",
                 "static bool try_rdrand64(uint64_t *value) { return host_rdrand(value); }"),
                ("static uint64_t read_identifier_tsc(",
                 "static uint64_t read_identifier_tsc() { return host_tsc(); }"),
            ):
                source = source.replace(function(source, signature), replacement)
            (work / "rng_production.inc").write_text(source)
            shutil.copyfile(ROOT / "OpenXJ380/include/rng.h", work / "rng.h")
            self.assertEqual((ROOT / "include/rng.h").read_bytes(), (work / "rng.h").read_bytes())
            (work / "virtio").mkdir()
            shutil.copyfile(ROOT / "OpenXJ380/include/virtio/rng.h", work / "virtio/rng.h")
            (work / "dlinker.h").write_text("#pragma once\n#define EXPORT_SYMBOL(name)\n")
            (work / "cpu").mkdir()
            (work / "cpu/lock.h").write_text("""#pragma once
#include <mutex>
extern thread_local unsigned host_lock_depth;
struct spin_t { std::mutex value; };
#define SPIN_INIT {}
inline void spin_lock(spin_t *lock) { lock->value.lock(); ++host_lock_depth; }
inline void spin_unlock(spin_t *lock) { --host_lock_depth; lock->value.unlock(); }
""")
            (work / "krlibc.h").write_text("#pragma once\n#include <cstdint>\n#include <cstring>\n")
            (work / "proto.hpp").write_text("""#pragma once
#include <cstdint>
uint64_t nanoTime();
void write_serial_fmt(const char *, ...);
void asm_cpuid(uint32_t, uint32_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *);
""")
            (work / "rtc.h").write_text("#pragma once\n#include <cstdint>\nuint64_t realtime_ns();\n")
            (work / "task").mkdir()
            (work / "task/pcb.h").write_text("#pragma once\nvoid *get_current_task();\n")
            binary = work / "rng"
            result = subprocess.run([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-pthread", "-I", str(work),
                str(ROOT / "tests/rng_harness.cpp"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            result = subprocess.run([str(binary)], env=environment, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("CPUID, source priority, secure readiness, reseed and identifier fallback passed", result.stdout)
            print(result.stdout, end="", flush=True)


if __name__ == "__main__":
    unittest.main()
