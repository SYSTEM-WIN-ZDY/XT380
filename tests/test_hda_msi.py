"""Run HDA's production MSI setup and IRQ dispatch against a PCI/MMIO model."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class HdaMsiTests(unittest.TestCase):
    def test_capability_layout_routing_and_irq_wakeup(self):
        source = (ROOT / "OpenXJ380/driver/hda/hda.cpp").read_text()
        functions = "\n".join(function(source, marker) for marker in (
            "static uint32_t hda_pci_read(", "static void hda_pci_write(",
            "static uint32_t hda_find_msi(", "static int hda_reserve_irq_vector()",
            "static bool hda_route_msi(", "void hda_audio_set_worker(",
            'extern "C" void hda_interrupt_handler(',
        ))
        program = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#define PCI_CONF_COMMAND 4
#define PCI_CAPABILITY_LIST 0x34
#define PCI_CAP_ID_MSI 5
#define X86_64_INTR_GATE 0x8e
#define RING0 0
struct pci_device_op_t {
    uint32_t (*read)(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
    void (*write)(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
};
struct pci_device_t { uint8_t bus, slot, func; uint16_t segment; pci_device_op_t *op; };
struct IDT_GATE_TYPE { uint16_t offset_1, selector; uint8_t ist, type_attributes;
                       uint16_t offset_2; uint32_t offset_3, zero; };
IDT_GATE_TYPE idt_gate[256];
static uint32_t config[64], destination, config_reads;
static unsigned installs, serial_messages, eois, completions, wakeups;
static bool refuse_enable;
static uintptr_t hda_base = 0x10000, hda_output_base = 0x20000;
static uint32_t interrupt_status;
static uint8_t stream_status;
struct thread_control_block { bool waiting; } worker;
static thread_control_block *audio_worker, *last_woken;
static bool audio_owned;
static uint64_t audio_irq_count;
static void undefined_interrupt() {}
static void hda_interrupt() {}
static void other_interrupt() {}
static void gate(unsigned vector, void (*handler)())
{
    uintptr_t p = (uintptr_t)handler;
    idt_gate[vector] = {(uint16_t)p, 8, 0, 0x8e, (uint16_t)(p >> 16), (uint32_t)(p >> 32), 0};
}
static void init_idt_desc(unsigned vector, unsigned type, void (*handler)(), unsigned ring, void *data)
{
    assert(type == X86_64_INTR_GATE && !ring && !data && handler == hda_interrupt);
    ++installs; gate(vector, handler);
}
static uint64_t lapic_id() { return destination; }
static void write_serial_fmt(const char *, ...) { ++serial_messages; }
static uint32_t pci_read(uint32_t, uint32_t, uint32_t, uint32_t segment, uint32_t offset)
{
    assert(segment == 7 && offset <= 0xfc && offset % 4 == 0);
    assert(++config_reads < 100); return config[offset / 4];
}
static void pci_write(uint32_t, uint32_t, uint32_t, uint32_t segment, uint32_t offset, uint32_t value)
{
    assert(segment == 7 && offset <= 0xfc && offset % 4 == 0);
    if (offset == 0x60 && (value & (1U << 16)) && refuse_enable) value &= ~(1U << 16);
    config[offset / 4] = value;
}
static uint32_t mem_get32(uintptr_t address)
{ assert(address == hda_base + 0x24); return interrupt_status; }
static uint8_t mem_get8(uintptr_t address)
{ assert(address == hda_output_base + 3); return stream_status; }
static void hda_handle_buffer_completion() { ++completions; stream_status = 0; }
static void send_eoi() { ++eois; }
static void scheduler_wake_task(thread_control_block *thread)
{ assert(thread == &worker); last_woken = thread; if (thread->waiting) ++wakeups; }
''' + functions + r'''
static pci_device_op_t ops = {pci_read, pci_write};
static pci_device_t device = {2, 3, 1, 7, &ops};
static void setup(uint16_t control = 0)
{
    memset(config, 0, sizeof(config));
    for (unsigned i = 0; i < 256; ++i) gate(i, undefined_interrupt);
    config[PCI_CONF_COMMAND / 4] = 1U << 20;
    config[PCI_CAPABILITY_LIST / 4] = 0x60;
    config[0x60 / 4] = ((uint32_t)control << 16) | 5;
    destination = 3; installs = serial_messages = config_reads = 0; refuse_enable = false;
}
int main()
{
    setup((1U << 7) | (1U << 8) | (7U << 4));
    config[0x70 / 4] = 0xffffffffU;
    assert(hda_route_msi(&device));
    assert(installs == 1 && serial_messages == 1);
    assert(config[0x64 / 4] == 0xfee03000U && !config[0x68 / 4]);
    assert(config[0x6c / 4] == 0x4050 && config[0x70 / 4] == 0xfffffffeU);
    assert((config[0x60 / 4] & (0x71U << 16)) == (1U << 16));
    setup();
    gate(0x50, other_interrupt);
    config[0x68 / 4] = 0xabcd0000U;
    assert(hda_route_msi(&device) && config[0x68 / 4] == 0xabcd4051U);
    setup(1); destination = 256;
    assert(!hda_route_msi(&device) && !installs && !(config[0x60 / 4] & (1U << 16)));
    setup(); config[PCI_CONF_COMMAND / 4] = 0;
    assert(!hda_route_msi(&device) && !installs);
    setup();
    config[PCI_CAPABILITY_LIST / 4] = 0x40;
    config[0x40 / 4] = 0x4401; config[0x44 / 4] = 0x4001;
    assert(!hda_route_msi(&device) && !installs && config_reads < 8);
    setup(); config[PCI_CAPABILITY_LIST / 4] = 0xf8;
    config[0xf8 / 4] = (1U << 23) | 5;
    assert(!hda_route_msi(&device) && !installs);
    setup(1);
    for (unsigned i = 0x50; i < 0xe0; ++i) gate(i, other_interrupt);
    assert(!hda_route_msi(&device) && !installs && !(config[0x60 / 4] & (1U << 16)));
    setup(); refuse_enable = true;
    assert(!hda_route_msi(&device) && !(config[0x60 / 4] & (1U << 16)));

    // Idle, stale and unrelated interrupts cannot make the service spin.
    hda_audio_set_worker(&worker); worker.waiting = true; audio_owned = true;
    interrupt_status = 0; stream_status = 4;
    hda_interrupt_handler(nullptr, 0);
    assert(eois == 1 && !completions && !wakeups && !audio_irq_count);
    interrupt_status = 1U << 31; stream_status = 0;
    hda_interrupt_handler(nullptr, 0);
    assert(eois == 2 && !completions && !wakeups);
    stream_status = 4;
    unsigned before = serial_messages;
    hda_interrupt_handler(nullptr, 0);
    assert(eois == 3 && completions == 1 && wakeups == 1 && last_woken == &worker && audio_irq_count == 1);
    assert(serial_messages == before);
    stream_status = 0x10; // A hardware error wakes the worker for deferred reporting.
    hda_interrupt_handler(nullptr, 0);
    assert(completions == 2 && wakeups == 2 && audio_irq_count == 2 && serial_messages == before);
    hda_audio_set_worker(nullptr); stream_status = 4;
    hda_interrupt_handler(nullptr, 0);
    assert(completions == 3 && wakeups == 2);
    puts("HDA 32/64-bit MSI setup, bounded capability lists, vector ownership and IRQ wakeups passed");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-hda-msi-") as temporary:
            work = Path(temporary)
            (work / "msi.cpp").write_text(program)
            binary = work / "msi"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-g", "-O1",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", str(work / "msi.cpp"), "-o", str(binary)],
                           check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
