// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <vector>

constexpr unsigned MAX_CPU_NUM = 8;
constexpr uint32_t CPUID_EDX_APIC = 1U << 9;
struct lock_queue {};
struct tss_t { uint64_t rsp[3]; };
static tss_t tss0;
struct PROCESSOR_INFO { uint64_t lapic_id; lock_queue *scheduler_queue; tss_t tss0 = {}; };
struct XSK_SMP_INFO { size_t cpu_count; uint32_t bsp_lapic_id; PROCESSOR_INFO pcr_inf[MAX_CPU_NUM]; };
static XSK_SMP_INFO state, *xsi = &state;
[[maybe_unused]] static PROCESSOR_INFO *single_cpu_identity;
static struct { bool x2Apic = true; } ApicInfo;
static lock_queue queue;
struct Registers { uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0; };
static std::map<uint32_t, Registers> leaves;
static std::vector<uint32_t> cpuid_calls;
static unsigned hardware_reads, aux_reads, msr_writes;
static uint64_t aux_value;
static bool broken_readback;

static void asm_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *eax, uint32_t *ebx,
                      uint32_t *ecx, uint32_t *edx)
{
    assert(subleaf == 0 && leaves.count(leaf));
    cpuid_calls.push_back(leaf);
    Registers value = leaves.at(leaf);
    *eax = value.eax; *ebx = value.ebx; *ecx = value.ecx; *edx = value.edx;
}

static uint64_t mock_cpu_identity_aux_read()
{
    ++aux_reads;
    return broken_readback ? 0 : aux_value;
}

static void wrmsr(uint32_t reg, uint64_t value)
{
    assert(reg == 0xc0000103U && value <= UINT32_MAX);
    ++msr_writes;
    aux_value = value;
}

static uint64_t lapic_id() { ++hardware_reads; return 0x102; }

// Stop at the existing fatal diagnostic before executing privileged HLT.
struct MissingCpu {};
[[noreturn]] static void write_serial_string(const char *) { throw MissingCpu{}; }

#include "identity_aux.inc"
#include "current_cpu.inc"
#include "kernel_stack.inc"

static void reset(uint32_t max_leaf = 0x1f)
{
    state = {};
    tss0 = {};
    state.cpu_count = 2;
    state.bsp_lapic_id = 417;
    state.pcr_inf[0] = {417, &queue};
    state.pcr_inf[1] = {0x102, &queue};
    xsi = &state;
    single_cpu_identity = nullptr;
    leaves = {{0,{max_leaf}}, {7,{0,0,1U << 22,0}}, {0x1f,{0,1,0x100,0x102}}};
    cpuid_calls.clear();
    hardware_reads = aux_reads = msr_writes = 0;
    aux_value = 0;
    broken_readback = false;
    cpu_identity_aux_ready = cpu_identity_aux_topology_done = cpu_identity_aux_unavailable = false;
    cpu_identity_aux_prepared_count = 0;
    for (auto &prepared : cpu_identity_aux_prepared) prepared = 0;
}

static void test_kernel_stack()
{
    reset();
    xsi = nullptr;
    set_kernel_stack(1);
    assert(!tss0.rsp[0] && !hardware_reads && !aux_reads);

    // A lone published CPU uses the BSP's global TSS, never its per-CPU copy.
    xsi = &state;
    state.cpu_count = 1;
    prepare_cpu_identity_aux(&state.pcr_inf[0]);
    finish_cpu_identity_aux_topology();
    assert(cpu_identity_aux_ready);
    aux_reads = 0;
    cpuid_calls.clear();
    single_cpu_identity = &state.pcr_inf[0];
    assert(try_local_cpu_index() == 0);
    set_kernel_stack(2);
    assert(tss0.rsp[0] == 2 && !state.pcr_inf[0].tss0.rsp[0]);
    assert(!hardware_reads && !aux_reads && cpuid_calls.empty());

    // During AP startup the AP slot can exist beyond the published count.
    reset();
    state.cpu_count = 1;
    set_kernel_stack(3);
    assert(!tss0.rsp[0] && state.pcr_inf[1].tss0.rsp[0] == 3);
    assert(hardware_reads == 1 && !aux_reads);

    reset();
    state.bsp_lapic_id = 0x102; // BSP need not be the first firmware entry.
    state.pcr_inf[0].lapic_id = 0x202; // Same low byte as the BSP.
    prepare_cpu_identity_aux(&state.pcr_inf[0]);
    prepare_cpu_identity_aux(&state.pcr_inf[1]);
    finish_cpu_identity_aux_topology();
    cpuid_calls.clear();
    set_kernel_stack(4);
    aux_value = CPU_IDENTITY_AUX_TAG;
    set_kernel_stack(5);
    assert(tss0.rsp[0] == 4 && !state.pcr_inf[1].tss0.rsp[0] && state.pcr_inf[0].tss0.rsp[0] == 5);
    assert(!hardware_reads && cpuid_calls.empty());

    aux_value = CPU_IDENTITY_AUX_TAG + state.cpu_count;
    state.pcr_inf[1].scheduler_queue = nullptr; // Early BSP does not need a queue.
    set_kernel_stack(6);
    assert(tss0.rsp[0] == 6 && hardware_reads == 1);
    state.bsp_lapic_id = state.pcr_inf[0].lapic_id;
    try
    {
        set_kernel_stack(7); // Unknown AP must fail closed.
        assert(false);
    }
    catch (const MissingCpu &) {}
    assert(hardware_reads == 2 && tss0.rsp[0] == 6 && !state.pcr_inf[1].tss0.rsp[0]);
}

int main()
{
    test_kernel_stack();
    reset();
    assert(current_cpu_from_aux() == nullptr && aux_reads == 0);
    prepare_cpu_identity_aux(&state.pcr_inf[0]);
    assert(!cpu_identity_aux_ready && msr_writes == 1 && aux_value == CPU_IDENTITY_AUX_TAG);
    finish_cpu_identity_aux_topology();
    assert(!cpu_identity_aux_ready); // An AP has not initialized its register.
    unsigned reads = aux_reads;
    assert(current_cpu_from_aux() == nullptr && aux_reads == reads);
    assert(try_local_cpu_index() == MAX_CPU_NUM && aux_reads == reads);
    prepare_cpu_identity_aux(&state.pcr_inf[1]);
    assert(cpu_identity_aux_ready && msr_writes == 2 && aux_value == CPU_IDENTITY_AUX_TAG + 1);
    cpuid_calls.clear();
    assert(get_current_cpu() == &state.pcr_inf[1] && cpuid_calls.empty() && hardware_reads == 0);
    assert(try_local_cpu_index() == 1 && cpuid_calls.empty() && hardware_reads == 0);
    aux_value = CPU_IDENTITY_AUX_TAG;
    assert(get_current_cpu() == &state.pcr_inf[0] && cpuid_calls.empty() && hardware_reads == 0);
    prepare_cpu_identity_aux(&state.pcr_inf[0]);
    assert(msr_writes == 2 && cpu_identity_aux_prepared_count == 2); // No double publication.

    for (uint64_t bad : {uint64_t(0), uint64_t(CPU_IDENTITY_AUX_TAG - 1),
                         uint64_t(CPU_IDENTITY_AUX_TAG + 2), uint64_t(CPU_IDENTITY_AUX_TAG + MAX_CPU_NUM),
                         uint64_t(1) << 40})
    {
        aux_value = bad;
        assert(current_cpu_from_aux() == nullptr);
        cpuid_calls.clear();
        assert(get_current_cpu() == &state.pcr_inf[1]);
        assert((cpuid_calls == std::vector<uint32_t>{0,0x1f}) && hardware_reads == 0);
    }
    aux_value = CPU_IDENTITY_AUX_TAG;
    state.pcr_inf[0].scheduler_queue = nullptr;
    assert(current_cpu_from_aux() == nullptr);

    reset();
    prepare_cpu_identity_aux(&state.pcr_inf[0]);
    prepare_cpu_identity_aux(&state.pcr_inf[1]);
    assert(!cpu_identity_aux_ready); // Both CPUs finished before the firmware scan.
    finish_cpu_identity_aux_topology();
    assert(cpu_identity_aux_ready);

    reset();
    prepare_cpu_identity_aux(&state.pcr_inf[0]);
    leaves[7] = {};
    prepare_cpu_identity_aux(&state.pcr_inf[1]);
    finish_cpu_identity_aux_topology();
    assert(cpu_identity_aux_unavailable && !cpu_identity_aux_ready && msr_writes == 1);
    reads = aux_reads;
    assert(current_cpu_from_aux() == nullptr && aux_reads == reads);
    cpuid_calls.clear();
    assert(get_current_cpu() == &state.pcr_inf[1] && aux_reads == reads);

    reset(1);
    prepare_cpu_identity_aux(&state.pcr_inf[0]);
    finish_cpu_identity_aux_topology();
    assert(cpu_identity_aux_unavailable && msr_writes == 0 && aux_reads == 0 && !cpu_identity_aux_ready);

    reset();
    broken_readback = true;
    prepare_cpu_identity_aux(&state.pcr_inf[0]);
    finish_cpu_identity_aux_topology();
    assert(cpu_identity_aux_unavailable && msr_writes == 1 && !cpu_identity_aux_ready);

    reset();
    state.cpu_count = 0;
    finish_cpu_identity_aux_topology();
    assert(!cpu_identity_aux_ready && aux_reads == 0);
    xsi = nullptr;
    assert(get_current_cpu() == nullptr && aux_reads == 0);
    std::puts("CPU AUX: all-CPU feature/register gate, BSP/AP ordering, sparse IDs, invalid tokens and CPUID fallback PASS");
}
