// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>
#include "apic/hpet.h"
#include "AHCI_DEADLINE_SOURCE"

static HpetInfo storage;
static HpetInfo *info = &storage;
static uint32_t hpetPeriodFs = 10000000;
static uint32_t hpetPeriod = 10;
static std::vector<uint32_t> script;
static size_t script_position;
static bool concurrent_reads;
static std::atomic<uint64_t> shared_counter;
static constexpr uint64_t step = 0x100001;

static uint32_t read_counter_word(unsigned index)
{
    if (concurrent_reads)
    {
        uint64_t value = shared_counter.fetch_add(step, std::memory_order_relaxed);
        return (uint32_t)(value >> (index * 32));
    }
    assert(script_position < script.size());
    return script[script_position++];
}

// This is the old nanoTime body, with only its 64-bit volatile MMIO read
// replaced by the device's two word reads. It demonstrates the regression;
// the current production functions below are extracted without algorithm edits.
static uint64_t legacy_nanoTime()
{
    if (info == (void *)0) return 0;
    uint64_t mcv = (uint64_t)read_counter_word(0);
    mcv |= (uint64_t)read_counter_word(1) << 32;
    return mcv * hpetPeriod;
}

#include "hpet_production_functions.inc"

int main()
{
    const uint64_t before = 0xffffffe0ULL * hpetPeriod;
    script = {0xfffffff0U, 1}; // Counter wraps after low, before high.
    script_position = 0;
    uint64_t torn = legacy_nanoTime();
    AhciDeadline old_deadline(before);
    assert(old_deadline.expired(torn, 30000000000ULL));
    assert(torn - before == 42949673120ULL);
    script = {0x20, 1};
    script_position = 0;
    assert(legacy_nanoTime() < torn); // The following sample goes backwards.

    script = {0, 0xfffffff0U, 1, 1, 0x20, 1};
    script_position = 0;
    uint64_t stable = nanoTime();
    assert(stable == 0x100000020ULL * hpetPeriod);
    assert(script_position == 6); // A wrap forced a fresh complete snapshot.
    AhciDeadline fixed_deadline(before);
    assert(!fixed_deadline.expired(stable, 30000000000ULL));

    script = {7, 9, 7};
    script_position = 0;
    assert(nanoTime() == ((7ULL << 32) | 9) * hpetPeriod);
    assert(script_position == 3); // A stopped counter requires no special state.
    info = nullptr;
    assert(nanoTime() == 0);
    info = &storage;

    // Keep the 10ns device's former results, retain fractional-ns periods,
    // and check long uptimes using a host-only wide arithmetic oracle.
    for (uint32_t period_fs : {10000000U, 69841279U, 99999999U, UINT32_MAX})
    {
        hpetPeriodFs = period_fs;
        for (uint64_t counter : {0ULL, 1ULL, 999999ULL, 1000000ULL,
                                 21600ULL * 100000000, 7ULL * 86400 * 100000000,
                                 30ULL * 86400 * 100000000, 365ULL * 86400 * 100000000})
        {
            script = {(uint32_t)(counter >> 32), (uint32_t)counter, (uint32_t)(counter >> 32)};
            script_position = 0;
            unsigned __int128 expected = (unsigned __int128)counter * period_fs / 1000000;
            assert(expected <= UINT64_MAX);
            uint64_t converted = nanoTime();
            assert(converted == (uint64_t)expected);
            if (period_fs == 10000000) assert(converted == counter * hpetPeriod);
        }
    }
    hpetPeriodFs = 10000000;

    // Four CPU readers share the monotonically advancing device but no
    // software snapshot state. Large increments cross many low-word wraps.
    concurrent_reads = true;
    shared_counter = 0xfffffff0ULL;
    std::vector<std::thread> cpus;
    for (unsigned cpu = 0; cpu < 4; ++cpu)
    {
        cpus.emplace_back([]
        {
            uint64_t previous = 0;
            for (unsigned iteration = 0; iteration < 20000; ++iteration)
            {
                uint64_t begin = shared_counter.load(std::memory_order_relaxed);
                uint64_t value = nanoTime();
                uint64_t end = shared_counter.load(std::memory_order_relaxed);
                assert(value >= begin * hpetPeriod && value < end * hpetPeriod);
                assert(value >= previous);
                previous = value;
            }
        });
    }
    for (auto &cpu : cpus) cpu.join();
    puts("HPET split-MMIO wrap falsely expires 30s AHCI deadline; stable snapshot, four CPU readers and long uptimes passed");
}
