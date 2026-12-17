// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstddef>
#include <cstdint>

constexpr size_t MAX_CPU_NUM = 4;
struct alignas(32) KvmClockPage { uint8_t data[32]; };
static KvmClockPage kvm_pages[MAX_CPU_NUM];
static bool kvm_registered[MAX_CPU_NUM];
static uint32_t base = 0x40000000, features;
static bool hypervisor, signature = true;
static uint64_t flags, physical, value;
static uint32_t msr;
static unsigned writes, eois;
static size_t local = MAX_CPU_NUM;

struct Registers { uint32_t eax, ebx, ecx, edx; };
static Registers clock_cpuid(uint32_t leaf)
{
    if (leaf == 1 && hypervisor) return {0, 0, 1U << 31, 0};
    if (leaf == base && signature) return {base + 1, 0x4b4d564b, 0x564b4d56, 0x4d};
    if (leaf == base + 1) return {features, 0, 0, 0};
    return {};
}

static uint64_t page_virt_to_phys(uint64_t) { return physical; }
static uint64_t get_rflags() { return flags; }
static size_t try_local_cpu_index() { return local; }
static void wrmsr(uint32_t address, uint64_t data)
{
    ++writes;
    msr = address;
    value = data;
}

static void lapic_write(uint32_t reg, uint32_t data)
{
    assert(reg == 0xb0 && !data);
    ++eois;
}

#include "eoi.inc"

int main()
{
    physical = 0x1000;
    features = 1U << 6;
    prepare_kvm_cpu(0); // No hypervisor.
    hypervisor = true;
    signature = false;
    prepare_kvm_cpu(0);
    signature = true;
    prepare_kvm_cpu(MAX_CPU_NUM);
    physical = 0;
    prepare_kvm_cpu(0);
    physical = 0x1002;
    prepare_kvm_cpu(0);
    send_eoi();
    assert(!writes && !kvm_eoi_enabled && eois == 1);

    physical = 0x2000;
    features = (1U << 3) | (1U << 24);
    prepare_kvm_cpu(0);
    assert(kvm_clock_supported() && writes == 1 && msr == 0x4b564d01 && !kvm_eoi_enabled);
    base = 0x40000100;
    features = 1U << 6;
    prepare_kvm_cpu(1);
    assert(!kvm_clock_supported() && writes == 2 && msr == 0x4b564d04 && value == 0x2001);
    physical = 0x3000;
    prepare_kvm_cpu(2);
    assert(writes == 3 && value == 0x3001 && !kvm_registered[2]);

    kvm_eoi[1].word = 0x81;
    kvm_eoi[2].word = 1;
    send_eoi(); // CPU identity unavailable.
    local = 0;
    send_eoi(); // Clock-only CPU.
    local = 1;
    flags = 1U << 9;
    send_eoi(); // Caller can migrate.
    assert(eois == 4 && kvm_eoi[1].word == 0x81);
    flags = 0;
    send_eoi();
    assert(eois == 4 && kvm_eoi[1].word == 0x80 && kvm_eoi[2].word == 1);
    send_eoi();
    assert(eois == 5 && kvm_eoi[1].word == 0x80);
    local = 2;
    send_eoi();
    assert(eois == 5 && !kvm_eoi[2].word);
}
