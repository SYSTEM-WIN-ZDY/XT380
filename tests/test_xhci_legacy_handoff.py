#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the real xHCI ownership helper against the specified MMIO layout."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from test_block_access import function


ROOT = Path(__file__).resolve().parents[1]


class XhciLegacyHandoffTests(unittest.TestCase):
    def test_ownership_semaphores_control_offset_and_firmware_release(self):
        provider = (ROOT / "OpenXJ380/kmod/xhci/xhci.cpp").read_text()
        implementation = function(provider, "static void xhci_bios_handoff(")
        source = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
constexpr uint32_t XHCI_LEGACY_CAP_ID = 1;
constexpr uint32_t BIOS_OWNED = 1U << 16, OS_OWNED = 1U << 24;
struct xhci_controller { void *mmio; uint32_t ext_caps_off; };
alignas(8) static uint32_t registers[128];
static volatile uint32_t *support, *control;
static unsigned waits, writes, owned_reads;
static bool release_firmware;
static uint32_t xhci_read32(volatile const uint32_t *reg)
{
    if (reg == support && (*support & (BIOS_OWNED | OS_OWNED)) == (BIOS_OWNED | OS_OWNED))
    {
        ++owned_reads;
        if (release_firmware && owned_reads == 3) *support &= ~BIOS_OWNED;
    }
    return *reg;
}
static void xhci_write32(volatile uint32_t *reg, uint32_t value)
{
    // The ownership semaphore must be written independently of the BIOS byte.
    assert(reg == control);
    ++writes;
    *reg = value;
}
static void delay_ms_hp(uint64_t value) { assert(value == 1); ++waits; }
static void pr_info(const char *, ...) {}
'''
        source += implementation
        source += r'''
int main()
{
    for (unsigned scenario = 0; scenario != 5; ++scenario)
    {
        std::memset(registers, 0, sizeof(registers));
        waits = writes = owned_reads = 0;
        xhci_controller controller{registers, 0x40};
        support = &registers[0x40 / 4];
        control = support + 1;
        // USBLEGSUP is the capability header itself; USBLEGCTLSTS follows at +4.
        *support = XHCI_LEGACY_CAP_ID | (8U << 8);
        *control = 0x0000ffff;
        support[2] = 0x12345678; // Neither this nor the next capability may be overwritten.
        support[8] = 0x03000002;
        release_firmware = scenario == 2;
        if (scenario == 0) controller.ext_caps_off = 0;
        if (scenario == 2 || scenario == 3) *support |= BIOS_OWNED;
        if (scenario == 4)
        {
            // The legacy capability need not be the first extended capability.
            registers[0x20 / 4] = 2 | (8U << 8);
            controller.ext_caps_off = 0x20;
        }
        xhci_bios_handoff(&controller);
        assert(support[2] == 0x12345678 && support[8] == 0x03000002);
        if (scenario == 0)
        {
            assert(!writes && !waits && !(*support & OS_OWNED));
            continue;
        }
        assert(*support & OS_OWNED);
        assert((*support & 0xffff) == (XHCI_LEGACY_CAP_ID | (8U << 8)));
        assert(writes == 1 && !*control);
        if (scenario == 2) assert(!(*support & BIOS_OWNED) && waits == 2);
        else if (scenario == 3) assert((*support & BIOS_OWNED) && waits == 1000);
        else assert(!(*support & BIOS_OWNED) && !waits);
    }
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-xhci-ownership-") as temporary:
            work = Path(temporary)
            path = work / "handoff.cpp"
            path.write_text(source)
            binary = work / "handoff"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-g", "-O1", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


if __name__ == "__main__":
    unittest.main()
