# SPDX-License-Identifier: Apache-2.0
"""Run the actual xHCI ring, HID refill, completion and unplug paths against fake DMA."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_graphics_mouse_input import function_source

ROOT = Path(__file__).resolve().parents[1]
USB = ROOT / "OpenXJ380/kmod/xhci"


def program():
    source = (USB / "xhci.cpp").read_text()
    header = (USB / "xhci.h").read_text()
    keyboard = (ROOT / "include/ps2/keyboard.h").read_text()
    yield r"""
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
constexpr unsigned PAGE_SIZE = 4096;
#define XHCI_DIAG_OK(x) ((void)0)
#define XHCI_DIAG_FAIL(x) ((void)0)
"""
    yield function_source(keyboard, "enum special_key_code") + ";"
    for kind in ("enum xhci_trb_type", "enum xhci_completion_code", "struct xhci_trb {",
                 "struct xhci_ring {", "enum xhci_hid_kind", "struct xhci_hid_state {"):
        yield function_source(header, kind) + ";"
    for line in header.splitlines():
        if line.startswith(("#define XHCI_TRB_", "#define XHCI_RING_TRBS", "#define XHCI_STS_HCH",
                            "#define XHCI_CONTEXTS")):
            yield line
    yield ADAPTER
    for signature in ("static inline uint64_t xhci_trb_ptr(", "static inline uint32_t xhci_trb_completion_code(",
                      "static inline uint32_t xhci_trb_status_field(", "static const char *xhci_hid_kind_name(",
                      "static bool xhci_ring_index_before_or_at_target(", "static void xhci_ring_write_trb(",
                      "static void xhci_ring_wrap(", "static void xhci_ring_enqueue_ptr(",
                      "static void xhci_ring_complete("):
        yield function_source(source, signature)
    yield source[source.index("static bool xhci_keyboard_usage_present("):source.index("static int xhci_wait_bit(")]
    for signature in ("static unsigned xhci_hid_depth(", "static void xhci_complete_hid(",
                      "static int xhci_submit_hid_transfer(", "static void xhci_release_hid(",
                      "static void xhci_release_slot("):
        yield function_source(source, signature)
    yield CASES


ADAPTER = r"""
struct xhci_slot_state {
    bool used;
    unsigned slot_id;
    xhci_hid_state hid;
    xhci_ring ep0_ring;
    void *config_buffer, *output_ctx, *usbdev;
    uint64_t output_ctx_phys;
};
struct Registers { uint32_t usb_sts; };
struct DeviceContext { uint32_t ptr_low, ptr_high; };
struct xhci_controller {
    unsigned event_lock, context_size;
    Registers *op;
    DeviceContext dcbaa[2];
};
static xhci_slot_state slot;
static Registers regs;
static xhci_controller controller{0, 32, &regs, {}};
static xhci_trb ring[XHCI_RING_TRBS];
static uint8_t page[PAGE_SIZE];
static unsigned rings, frees, stops, mouse_reports;
static bool timeout;
static std::vector<int> edges;
static void keyboard_usb_key_event(uint8_t code, uint8_t, bool down) { edges.push_back(down ? code : -int(code)); }
static void mouse_inject_report(int, int, int, int) { ++mouse_reports; }
static void xhci_lock_u32(unsigned *lock) { assert(!*lock); *lock = 1; }
static void xhci_unlock_u32(unsigned *lock) { assert(*lock); *lock = 0; }
static uint32_t xhci_read32(uint32_t *reg) { return *reg; }
static void pr_info(const char *, ...) {}
static void xhci_doorbell(xhci_controller *c, unsigned id, unsigned ep) {
    assert(c->event_lock && id == 1 && ep == 3); ++rings;
}
static int xhci_cmd_disable_slot(xhci_controller *c, unsigned id) {
    assert(id == 1 && !c->event_lock && !slot.hid.ready);
    for (auto key : slot.hid.prev_report) assert(key == 0);
    ++stops;
    return timeout ? -1 : 0;
}
static void xhci_release_msc(xhci_slot_state *) {}
static void xhci_ring_free(xhci_ring *) { assert(!controller.event_lock && stops); }
static void xhci_dma_free(void *ptr, uint64_t, size_t size) {
    if (ptr == page) {
        assert(!controller.event_lock && stops && size <= sizeof(page));
        ++frees;
    }
}
"""

CASES = r"""
static unsigned cursor, cycle;
static void connect(uint64_t base, uint8_t kind = XHCI_HID_KEYBOARD, unsigned bytes = 8)
{
    slot = {};
    slot.used = slot.hid.ready = true;
    slot.slot_id = 1;
    auto &h = slot.hid;
    h.kind = kind;
    h.endpoint_epid = 3;
    h.report_buffer = page;
    h.report_buffer_phys = 0x100000;
    h.report_buffer_len = bytes;
    h.ring.count = XHCI_RING_TRBS;
    h.ring.trbs = ring;
    h.ring.phys = base;
    h.ring.link_trb = true;
    cycle = h.ring.cycle_state = 1;
    cursor = rings = frees = stops = 0;
    memset(ring, 0, sizeof(ring));
    xhci_submit_hid_transfer(&controller, &slot);
    assert(rings == 1 && !controller.event_lock);
}

// Hardware writes all snapshots *before* any host callback runs. A single
// buffer cannot capture a release and the next short press during this gap.
static xhci_trb receive(unsigned usage, unsigned bytes = 8)
{
    auto &h = slot.hid;
    if (cursor == XHCI_RING_TRBS - 1) {
        assert((ring[cursor].control & XHCI_TRB_C) == cycle);
        assert(ring[cursor].control & XHCI_TRB_LINK_TC);
        assert(xhci_trb_ptr(&ring[cursor]) == h.ring.phys);
        cycle ^= 1;
        cursor = 0;
    }
    const auto &trb = ring[cursor];
    assert((trb.control & XHCI_TRB_C) == cycle && (trb.control & XHCI_TRB_IOC));
    const uint64_t offset = xhci_trb_ptr(&trb) - h.report_buffer_phys;
    assert(offset + trb.status <= sizeof(page) && trb.status == h.report_buffer_len && bytes <= trb.status);
    memset(page + offset, 0, bytes);
    if (bytes >= 3) page[offset + 2] = usage;
    const uint64_t ptr = h.ring.phys + cursor++ * sizeof(trb);
    uint32_t code = bytes == trb.status ? XHCI_CC_SUCCESS : XHCI_CC_SHORT_PACKET;
    return {uint32_t(ptr), uint32_t(ptr >> 32), (code << 24) | (trb.status - bytes), 0};
}

static void complete(xhci_trb event)
{
    xhci_lock_u32(&controller.event_lock);
    xhci_complete_hid(&slot, &event);
    xhci_unlock_u32(&controller.event_lock);
}

int main()
{
    connect(0x200000);
    auto &h = slot.hid;
    assert(h.pending == 8);
    xhci_submit_hid_transfer(&controller, &slot);
    assert(rings == 1);
    std::vector<int> expected;
    unsigned pressed = 0;
    for (unsigned round = 0; round < 256; ++round) {
        std::vector<xhci_trb> batch;
        unsigned count = 8 - round % 8;
        for (unsigned i = 0; i < count; ++i) {
            if (pressed) { expected.push_back(-int(pressed)); pressed = 0; }
            else { pressed = 4 + (round % 26); expected.push_back(int(pressed)); }
            batch.push_back(receive(pressed));
        }
        if (count > 1) complete(batch.back()); // A stale/out-of-order completion cannot retire the head.
        assert(h.pending == 8);
        for (auto event : batch) {
            complete(event);
            complete(event); // A duplicate event cannot consume the next DMA buffer.
        }
        assert(expected == edges && h.pending == 8 - count);
        xhci_submit_hid_transfer(&controller, &slot);
        assert(h.pending == 8 && !controller.event_lock && rings == round + 2);
    }
    assert(!pressed);
    edges.clear();
    complete(receive(5));
    complete(receive(0, 0));
    complete(receive(0, 4));
    complete(receive(1)); // ErrorRollOver
    complete(receive(5));
    assert(edges == std::vector<int>{5});
    auto stale = receive(0);
    timeout = true;
    xhci_release_slot(&controller, &slot);
    assert(!frees && stops == 1 && !h.ready && (edges == std::vector<int>{5, -5}));
    complete(stale);
    xhci_submit_hid_transfer(&controller, &slot);
    assert(edges.size() == 2 && !frees);
    timeout = false;
    xhci_release_slot(&controller, &slot);
    assert(frees == 1 && !slot.used && edges.size() == 2);
    connect(0x300000, XHCI_HID_KEYBOARD, 1024);
    complete(stale);
    assert(h.pending == 4);
    complete(receive(6)); // 8-byte boot packet on a larger interrupt endpoint
    complete(receive(0));
    assert((edges == std::vector<int>{5, -5, 6, -6}));
    xhci_release_slot(&controller, &slot);
    assert(frees == 1 && stops == 1 && !slot.used);
    connect(0x400000, XHCI_HID_MOUSE);
    assert(h.pending == 1);
    complete(receive(0, 3));
    assert(!h.pending && mouse_reports == 1);
    xhci_release_slot(&controller, &slot);
    assert(frees == 1 && stops == 1 && !slot.used);
}
"""


class XhciKeyboardQueueTests(unittest.TestCase):
    def test_delayed_service_ring_wrap_and_disconnect(self):
        with tempfile.TemporaryDirectory(prefix="xj380-hid-queue-") as directory:
            work = Path(directory)
            source = work / "hid.cpp"
            source.write_text("\n".join(program()))
            binary = work / "hid"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            str(source), "-o", str(binary)], check=True)
            subprocess.run([binary], check=True, timeout=10,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
