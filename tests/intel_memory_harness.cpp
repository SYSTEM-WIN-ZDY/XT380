// Independently decode the real GGTT entries and track DMA lifetime. This is
// memory ownership validation, not a model claiming to execute an Intel GPU.
#include "../kmod/gpu/intel/intel_memory.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace {
std::map<uint64_t, GpuDmaBuffer> allocations;
uint64_t                         next_physical = 0x1400000;
bool                             fail_dma{};

struct Invalidation
{
    G2DStatus result = G2D_OK;
    uint32_t  calls{};
};

G2DStatus invalidate(void *context)
{
    auto &state = *static_cast<Invalidation *>(context);
    ++state.calls;
    return state.result;
}

uint64_t decode(gpu::IntelGeneration generation, uint64_t pte)
{
    assert(pte & 1);
    if (generation == gpu::IntelGeneration::Haswell)
    {
        assert(!(pte & 0xe)); // UC rather than cached ring/staging pages.
        return (pte & 0xfffff000ULL) | ((pte & 0x7f0) << 28);
    }
    assert((pte & 0xfff) == 1);
    return pte & 0x7ffffff000ULL;
}

template <typename Entry>
void exercise(gpu::IntelGeneration generation)
{
    alignas(8) std::array<Entry, 64> table{};
    for (uint32_t i = 0; i < table.size(); ++i)
        table[i] = Entry((i << 20) | ((i < 12 || i >= 44) ? 0x801 : 0x802));
    const auto               baseline = table;
    Invalidation             state{};
    gpu::IntelGgtt           arena;
    gpu::IntelGttAllocation *first = reinterpret_cast<gpu::IntelGttAllocation *>(1);
    assert(arena.allocate(4096, &first) == G2D_DEVICE_LOST && !first);
    assert(arena.release(nullptr) == G2D_OK && arena.close_after_stop() == G2D_OK);
    assert(arena.initialize(generation, table.data(), sizeof(table), 0, 64, invalidate, &state) == G2D_BUSY);
    assert(arena.initialize(generation, table.data(), sizeof(table), 60, 5, invalidate, &state) == G2D_INVALID);
    assert(arena.initialize(generation, table.data(), sizeof(table), 12, 32, invalidate, &state) == G2D_OK);
    assert(arena.initialize(generation, table.data(), sizeof(table), 12, 32, invalidate, &state) == G2D_BUSY);
    assert(arena.healthy() && state.calls == 0 && table == baseline);
    assert(arena.allocate(0, &first) == G2D_INVALID && !first);
    assert(arena.allocate(32U * 1024 * 1024 + 1, &first) == G2D_INVALID && !first);
    assert(arena.allocate(4096, nullptr) == G2D_INVALID);
    assert(arena.allocate_aligned(4096, 0, &first) == G2D_INVALID && !first);
    assert(arena.allocate_aligned(4096, 12288, &first) == G2D_INVALID && !first);
    assert(arena.allocate(32 * 4096, &first) == G2D_NO_MEMORY && allocations.empty());
    fail_dma = true;
    assert(arena.allocate(4096, &first) == G2D_NO_MEMORY && !first && table == baseline);
    fail_dma = false;
    assert(arena.allocate(4097, &first) == G2D_OK);
    gpu::IntelGttAllocation *second{};
    assert(arena.allocate(4096, &second) == G2D_OK);
    assert(first->address == 12 * 4096 && first->pages == 2);
    assert(second->address == 15 * 4096 && second->pages == 1);
    assert(allocations.size() == 2 && state.calls == 2);
    for (const auto *allocation : {first, second})
    {
        assert(allocations.count(allocation->memory.physical) == 1);
        for (uint32_t i = 0; i < allocation->pages; ++i)
            assert(decode(generation, table[12 + allocation->first + i]) ==
                   allocation->memory.physical + uint64_t(i) * 4096);
        const uint32_t guard = 12 + allocation->first + allocation->pages;
        assert(table[guard] == baseline[guard]);
    }
    gpu::IntelGttAllocation foreign{};
    assert(arena.release(&foreign) == G2D_INVALID && allocations.size() == 2);
    assert(arena.release(first) == G2D_OK && allocations.size() == 1);
    for (uint32_t i = 0; i < 600; ++i)
    {
        assert(arena.allocate((i & 1) ? 4097 : 4096, &first) == G2D_OK);
        assert(first->address == 12 * 4096);
        assert(arena.release(first) == G2D_OK);
    }
    assert(arena.release(second) == G2D_OK && allocations.empty() && table == baseline);

    assert(arena.allocate_aligned(4097, 32 * 1024, &first) == G2D_OK);
    assert(first->address == 16 * 4096 && !(first->address & (32 * 1024 - 1)));
    assert(arena.release(first) == G2D_OK && allocations.empty() && table == baseline);

    // Failure after publication must neither free DMA nor claim a retryable
    // rejection. The device owner must stop engines before retiring the journal.
    for (G2DStatus failure : {G2D_PENDING, G2D_BUSY, G2D_NO_MEMORY, G2D_TIMED_OUT})
    {
        const auto expected = failure == G2D_TIMED_OUT ? G2D_TIMED_OUT : G2D_DEVICE_LOST;
        assert(arena.allocate(4096, &first) == G2D_OK);
        state.result = failure;
        assert(arena.release(first) == expected && allocations.size() == 1 && !arena.healthy());
        second = first;
        assert(arena.allocate(4096, &second) == G2D_DEVICE_LOST && !second);
        assert(arena.release(first) == G2D_DEVICE_LOST && allocations.size() == 1);
        assert(arena.close_after_stop() == G2D_OK && allocations.empty() && table == baseline);

        assert(arena.initialize(generation, table.data(), sizeof(table), 12, 32, invalidate, &state) == G2D_OK);
        assert(arena.allocate(4097, &first) == expected && !first && allocations.size() == 1);
        assert(!arena.healthy());
        assert(arena.close_after_stop() == G2D_OK && allocations.empty() && table == baseline);
        state.result = G2D_OK;
        assert(arena.initialize(generation, table.data(), sizeof(table), 12, 32, invalidate, &state) == G2D_OK);
    }
    // A competing owner changing a free PTE is detected before DMA publication.
    table[12] |= 1;
    assert(arena.allocate(4096, &first) == G2D_DEVICE_LOST && !first && allocations.empty());
    assert(arena.close_after_stop() == G2D_OK && table == baseline);
    assert(arena.close_after_stop() == G2D_OK);
}
} // namespace

extern "C" G2DStatus gpu_dma_allocate(uint64_t bytes, GpuDmaBuffer *buffer)
{
    *buffer = {};
    if (fail_dma) return G2D_NO_MEMORY;
    bytes      = (bytes + 4095) & ~4095ULL;
    void *data = std::aligned_alloc(4096, bytes);
    assert(data);
    std::memset(data, 0, bytes);
    *buffer = {next_physical, bytes, data};
    assert(allocations.emplace(buffer->physical, *buffer).second);
    next_physical += bytes + 0x9000;
    return G2D_OK;
}

extern "C" void gpu_dma_release(GpuDmaBuffer *buffer)
{
    if (!buffer->data) return;
    assert(allocations.erase(buffer->physical) == 1);
    std::free(buffer->data);
    *buffer = {};
}

int main()
{
    for (auto generation : {gpu::IntelGeneration::Haswell, gpu::IntelGeneration::Skylake})
    {
        for (uint64_t physical : {0ULL, 0xfffff000ULL, 0x100000000ULL, 0x2134567000ULL, (1ULL << 39) - 4096})
        {
            uint64_t pte{};
            assert(gpu::intel_ggtt_pte(generation, physical, &pte) == G2D_OK);
            assert(decode(generation, pte) == physical);
        }
        for (uint64_t physical : {1ULL, 4095ULL, 0xfffff001ULL, 1ULL << 39})
        {
            uint64_t pte = ~0ULL;
            assert(gpu::intel_ggtt_pte(generation, physical, &pte) == G2D_INVALID && pte == 0);
        }
    }
    uint64_t pte = ~0ULL;
    assert(gpu::intel_ggtt_pte(static_cast<gpu::IntelGeneration>(0), 4096, &pte) == G2D_UNSUPPORTED && pte == 0);
    assert(gpu::intel_ggtt_pte(gpu::IntelGeneration::Haswell, 4096, nullptr) == G2D_INVALID);
    exercise<uint32_t>(gpu::IntelGeneration::Haswell);
    exercise<uint64_t>(gpu::IntelGeneration::Skylake);
    assert(allocations.empty());
    std::puts("Intel GGTT: physical page walks, guards, reuse, firmware preservation and DMA quarantine passed");
}
