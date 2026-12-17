#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <vector>

constexpr unsigned MAX_CPU_NUM = 8;
constexpr uint32_t CPUID_EDX_APIC = 1U << 9;
struct lock_queue {};
struct PROCESSOR_INFO { uint64_t lapic_id; lock_queue *scheduler_queue; };
struct XSK_SMP_INFO { PROCESSOR_INFO pcr_inf[MAX_CPU_NUM]; };
static XSK_SMP_INFO state, *xsi;
static PROCESSOR_INFO *single_cpu_identity;
static struct { bool x2Apic; } ApicInfo;
static lock_queue queue;
struct Registers { uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0; };
static std::map<uint32_t, Registers> leaves;
static std::vector<uint32_t> calls;
static uint64_t hardware_id;
static unsigned hardware_reads;

static void asm_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *eax, uint32_t *ebx, uint32_t *ecx, uint32_t *edx)
{
    assert(subleaf == 0 && leaves.count(leaf));
    calls.push_back(leaf);
    Registers value = leaves.at(leaf);
    *eax = value.eax; *ebx = value.ebx; *ecx = value.ecx; *edx = value.edx;
}
static uint64_t lapic_id() { ++hardware_reads; return hardware_id; }
// The AUX fixture covers the production fast path; retain legacy-path coverage here.
static PROCESSOR_INFO *current_cpu_from_aux() { return nullptr; }

#include "current_cpu.inc"

static void reset(uint32_t max_leaf, bool x2 = false)
{
    state = {};
    xsi = &state;
    single_cpu_identity = nullptr;
    ApicInfo.x2Apic = x2;
    leaves.clear(); calls.clear(); hardware_reads = 0; hardware_id = 77;
    leaves[0] = {max_leaf};
}
static PROCESSOR_INFO *mapped(unsigned index, uint64_t id)
{
    state.pcr_inf[index] = {id, &queue};
    return &state.pcr_inf[index];
}
static Registers topology(uint32_t id) { return {0, 1, 0x100, id}; }

int main()
{
    reset(0x1f);
    xsi = nullptr;
    assert(get_current_cpu() == nullptr && calls.empty() && hardware_reads == 0);

    reset(0x1f);
    single_cpu_identity = mapped(0, 23);
    assert(get_current_cpu() == single_cpu_identity && calls.empty() && hardware_reads == 0);

    reset(0x1f);
    leaves[0x1f] = topology(417);
    auto expected = mapped(5, 417); // APIC ID is neither dense nor an array index.
    assert(get_current_cpu() == expected && hardware_reads == 0);
    assert((calls == std::vector<uint32_t>{0, 0x1f}));

    reset(0x0b);
    leaves[0x0b] = topology(19);
    expected = mapped(6, 19);
    assert(get_current_cpu() == expected && hardware_reads == 0);

    for (bool invalid_type : {false, true})
    {
        reset(0x1f);
        leaves[0x1f] = invalid_type ? Registers{0, 2, 0, 99} : Registers{};
        leaves[0x0b] = topology(37);
        expected = mapped(3, 37);
        assert(get_current_cpu() == expected && hardware_reads == 0);
        assert((calls == std::vector<uint32_t>{0, 0x1f, 0x0b}));
    }

    reset(0x0b);
    leaves[0x0b] = {};
    leaves[1] = {0, 73U << 24, 0, CPUID_EDX_APIC};
    expected = mapped(2, 73);
    assert(get_current_cpu() == expected && hardware_reads == 0);

    reset(1);
    leaves[1] = {0, 11U << 24, 0, CPUID_EDX_APIC};
    expected = mapped(7, 11);
    assert(get_current_cpu() == expected && hardware_reads == 0);

    reset(0x1f, true);
    leaves[0x1f] = topology(0x102);
    expected = mapped(4, 0x102);
    mapped(2, 2); // Never alias a full x2APIC identity to its low byte.
    assert(get_current_cpu() == expected && hardware_reads == 0);

    reset(0x0b, true);
    leaves[0x0b] = topology(0xffffffffU);
    expected = mapped(1, 0xffffffffU);
    assert(get_current_cpu() == expected && hardware_reads == 0);

    reset(0x1f, true);
    leaves[0x1f] = leaves[0x0b] = {};
    hardware_id = 0x102;
    expected = mapped(4, hardware_id);
    mapped(2, 2);
    assert(get_current_cpu() == expected && hardware_reads == 1);
    assert((calls == std::vector<uint32_t>{0, 0x1f, 0x0b})); // Leaf 1 is not queried in x2APIC mode.

    reset(0x0b);
    leaves[0x0b] = topology(12); // Virtual firmware identity does not match the initialized map.
    expected = mapped(5, hardware_id);
    assert(get_current_cpu() == expected && hardware_reads == 1);

    reset(1);
    leaves[1] = {0, 2U << 24, 0, 0}; // No APIC feature: high byte must not identify CPU 2.
    mapped(2, 2);
    expected = mapped(6, hardware_id);
    assert(get_current_cpu() == expected && hardware_reads == 1);

    reset(0);
    expected = mapped(3, hardware_id);
    assert(get_current_cpu() == expected && hardware_reads == 1);

    reset(0x0b);
    leaves[0x0b] = topology(12);
    state.pcr_inf[4].lapic_id = 12; // A descriptor without a scheduler queue is not initialized.
    hardware_id = 12;
    assert(get_current_cpu() == nullptr && hardware_reads == 1);
    std::puts("Current CPU identity: topology/legacy IDs, noncontiguous/full x2APIC, early boot and MMIO fallback PASS");
}
