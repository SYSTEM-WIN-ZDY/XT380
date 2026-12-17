# SPDX-License-Identifier: Apache-2.0
"""Exercise the production PCI entropy driver with MMIO/I/O and DMA adapters."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from test_block_access import function

ROOT = Path(__file__).resolve().parents[1]


class VirtioRngTests(unittest.TestCase):
    def test_transports_and_dma_completion_failures(self):
        source = (ROOT / "OpenXJ380/driver/virtio/rng.cpp").read_text()
        for signature, replacement in (
            ("static uint32_t io_read(", "static uint32_t io_read(uint16_t p, unsigned w) { return host_io_read(p, w); }"),
            ("static void io_write(", "static void io_write(uint16_t p, unsigned w, uint32_t v) { host_io_write(p, w, v); }"),
            ("static uint32_t mmio_read(", "static uint32_t mmio_read(volatile uint8_t *p, unsigned o, unsigned w) { return host_mmio_read(p, o, w); }"),
            ("static void mmio_write(", "static void mmio_write(volatile uint8_t *p, unsigned o, unsigned w, uint32_t v) { host_mmio_write(p, o, w, v); }"),
        ):
            source = source.replace(function(source, signature), replacement)
        source = re.sub(r"^#include.*$", "", source, flags=re.M)
        with tempfile.TemporaryDirectory(prefix="xj380-virtio-rng-") as directory:
            work = Path(directory)
            (work / "driver.inc").write_text(source)
            executable = work / "driver"
            subprocess.run(["clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-pthread", "-I", str(work),
                            str(ROOT / "tests/virtio_rng_harness.cpp"), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
