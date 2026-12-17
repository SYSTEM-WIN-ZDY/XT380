// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#include "../OpenXJ380/include/mm/tlb.h"

constexpr size_t MAX_CPU_NUM = 4;
constexpr uint64_t PAGE_SIZE = 4096, IF = 1U << 9;
constexpr uint32_t LAPIC_REG_ICR0 = 0x300;
static_assert(TLB_BATCH_PAGES == 64);

struct PROCESSOR_INFO
{
    void *current_task;
    std::vector<uint64_t> flushed;
    unsigned masks, restores, broadcasts, eois;
    bool servicing_peer;
};

enum Mode { Queued, Concurrent, BusyIcr };
static Mode mode;
static PROCESSOR_INFO cpus[MAX_CPU_NUM];
static size_t cpu_count;
static thread_local size_t current;
static thread_local uint64_t flags;
static unsigned pending;
static std::atomic<unsigned> receivers;

static size_t get_cpu_num() { return cpu_count; }
static PROCESSOR_INFO *get_cpu(size_t i) { assert(i < cpu_count); return &cpus[i]; }
static PROCESSOR_INFO *get_current_cpu() { return current < cpu_count ? get_cpu(current) : nullptr; }
static void send_eoi() { assert(!(flags & IF)); ++cpus[current].eois; }

static uint64_t tlb_mask_interrupts()
{
    ++cpus[current].masks;
    uint64_t saved = flags;
    flags &= ~IF;
    return saved;
}

static void tlb_restore_interrupts(uint64_t saved)
{
    assert(!(flags & IF));
    if (mode == Queued) assert(!pending);
    ++cpus[current].restores;
    flags = saved;
}

static void flush_tlb(uint64_t address);
static uint32_t lapic_read(uint32_t reg);
static void lapic_write(uint32_t reg, uint64_t value);
static void tlb_pause();
#include "tlb_production.inc"

// Give each sender a distinct range above 4 GiB, including adjacent batches.
static uint64_t base(size_t sender) { return (sender + 1ULL) << 32; }

static void flush_tlb(uint64_t address)
{
    assert(!(flags & IF));
    const size_t source = (address >> 32) - 1;
    assert(source < MAX_CPU_NUM);
    auto &cpu = cpus[current];
    if (source != current)
    {
        auto &request = tlb_requests[source];
        const auto sequence = __atomic_load_n(&request.sequence, __ATOMIC_ACQUIRE);
        // No page, including the last, may be invalidated after acknowledgement.
        assert(sequence != __atomic_load_n(&request.acknowledged[current], __ATOMIC_ACQUIRE));
        if (mode != Queued && !cpu.servicing_peer)
        {
            // Hold each first remote INVLPG until both masked senders are in
            // the peer service path. Neither can win the race and exit early.
            cpu.servicing_peer = true;
            ++receivers;
            while (receivers.load() < 2) std::this_thread::yield();
        }
    }
    cpu.flushed.push_back(address);
}

static uint32_t lapic_read(uint32_t reg)
{
    assert(reg == LAPIC_REG_ICR0 && !(flags & IF));
    // In this scenario the ICR stays busy until this CPU services its peer.
    return mode == BusyIcr && !cpus[current].servicing_peer ? 1U << 12 : 0;
}

static void lapic_write(uint32_t reg, uint64_t value)
{
    assert(!(flags & IF) && reg == LAPIC_REG_ICR0 && value == ((3U << 18) | TLB_SHOOTDOWN_VECTOR));
    auto &request = tlb_requests[current];
    assert(request.pages && request.pages <= TLB_BATCH_PAGES);
    ++cpus[current].broadcasts;
    assert(request.sequence == cpus[current].broadcasts);
    if (mode != Queued) return; // Both senders have IRQs masked. Keep their IPIs pending until after the join.
    assert(!pending);
    for (size_t i = 0; i < cpu_count; ++i)
        if (i != current && cpus[i].current_task) pending |= 1U << i;
}

static void deliver(size_t target)
{
    const size_t saved_cpu = current;
    const uint64_t saved_flags = flags;
    current = target;
    flags &= ~IF;
    const unsigned previous = cpus[target].eois;
    tlb_shootdown_handler();
    assert(cpus[target].eois == previous + 1);
    current = saved_cpu;
    flags = saved_flags;
}

static void tlb_pause()
{
    if (mode != Queued) return std::this_thread::yield();
    // Deliver just one remote IRQ per wait step. Waiting for a booting CPU
    // would exhaust this queue, and an early return leaves deliveries pending.
    assert(pending);
    unsigned target = __builtin_ctz(pending);
    pending &= ~(1U << target);
    deliver(target);
}

static void reset(Mode scenario, size_t count)
{
    mode = scenario;
    cpu_count = count;
    receivers = 0;
    pending = 0;
    for (size_t i = 0; i < MAX_CPU_NUM; ++i)
    {
        cpus[i] = {};
        cpus[i].current_task = i < count ? &cpus[i] : nullptr;
        tlb_requests[i] = {};
    }
}

static void issue(size_t source, uint32_t pages, bool single_page)
{
    current = source;
    const uint64_t initial = source == 0 ? 0x246 : 0x46; // Preserve both the enabled and disabled IF cases.
    flags = initial;
    if (single_page) tlb_invalidate_user_page(base(source));
    else tlb_invalidate_user_range(base(source), pages);
    assert(flags == initial);
    const unsigned batches = (pages + TLB_BATCH_PAGES - 1) / TLB_BATCH_PAGES;
    assert(cpus[source].masks == batches && cpus[source].restores == batches);
    assert(cpus[source].broadcasts == (cpu_count > 1 ? batches : 0));
    auto &request = tlb_requests[source];
    for (size_t i = 0; i < cpu_count; ++i)
        if (i != source && cpus[i].current_task)
            assert(__atomic_load_n(&request.acknowledged[i], __ATOMIC_ACQUIRE) == batches);
}

static void check_pages(size_t target, size_t source, unsigned pages, size_t offset = 0)
{
    const auto &flushed = cpus[target].flushed;
    assert(flushed.size() >= offset + pages);
    for (size_t i = 0; i < pages; ++i) assert(flushed[offset + i] == base(source) + i * PAGE_SIZE);
}

static void queued(size_t count, size_t source, unsigned pages, bool single_page = false)
{
    reset(Queued, count);
    if (count == MAX_CPU_NUM) cpus[1].current_task = nullptr; // AP has not started.
    issue(source, pages, single_page);
    for (size_t i = 0; i < MAX_CPU_NUM; ++i)
    {
        bool online = i == source || cpus[i].current_task;
        assert(cpus[i].eois == (online && i != source ? cpus[source].broadcasts : 0));
        if (online && i != source) deliver(i); // An already acknowledged IPI does no more work.
        assert(cpus[i].flushed.size() == (online ? pages : 0));
        if (online) check_pages(i, source, pages);
    }
}

static void concurrent(Mode scenario)
{
    reset(scenario, 2);
    std::thread first(issue, 0, 1, true);
    std::thread second(issue, 1, TLB_BATCH_PAGES, false);
    first.join();
    second.join();
    assert(receivers == 2);
    for (size_t i = 0; i < 2; ++i)
    {
        assert(cpus[i].eois == 0);
        deliver(i); // The real interrupt can arrive after direct service.
        assert(cpus[i].flushed.size() == 1 + TLB_BATCH_PAGES);
        check_pages(i, i, i ? TLB_BATCH_PAGES : 1);
        check_pages(i, 1 - i, i ? 1 : TLB_BATCH_PAGES, i ? TLB_BATCH_PAGES : 1);
    }
}

int main()
{
    queued(0, 0, 1, true); // Early boot, before get_current_cpu() is available.
    queued(1, 0, 1, true);
    queued(1, 0, 65);
    queued(4, 2, 0);
    queued(4, 2, 1, true);
    queued(4, 0, 64);
    queued(4, 2, 133);
    concurrent(Concurrent);
    concurrent(BusyIcr);
}
