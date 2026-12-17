// Walk the real SVGA page-table graph with independently assigned fake DMA addresses.
// This tests DMA ownership/encoding only; it does not model GPU rendering.
#include "../kmod/gpu/svga/svga_memory.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace {
std::map<uint64_t, GpuDmaBuffer> allocations;
uint64_t                         next_physical = 0x1200000;
int                              fail_after    = -1;

uint32_t read_pfn(uint32_t root, uint32_t index)
{
    const uint64_t physical = (uint64_t(root) << 12) + uint64_t(index) * 4;
    for (const auto &entry : allocations)
        if (physical >= entry.first && physical + 4 <= entry.first + entry.second.bytes)
            return *reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(entry.second.data) + physical -
                                                       entry.first);
    assert(false && "Page table references unpublished/freed DMA");
    return 0;
}
} // namespace

extern "C" G2DStatus gpu_dma_allocate(uint64_t bytes, GpuDmaBuffer *buffer)
{
    *buffer = {};
    if (fail_after == 0) return G2D_NO_MEMORY;
    if (fail_after > 0) --fail_after;
    bytes      = (bytes + 4095) & ~4095ULL;
    void *data = std::aligned_alloc(4096, bytes);
    assert(data);
    std::memset(data, 0, bytes);
    *buffer = {next_physical, bytes, data};
    allocations.emplace(buffer->physical, *buffer);
    next_physical += bytes + 0x7000; // A gap catches code that assumes different allocations are adjacent.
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
    gpu::SvgaMemory memory{};
    assert(gpu::svga_memory_allocate(0, &memory) == G2D_INVALID && allocations.empty());
    assert(gpu::svga_memory_allocate(32 * 1024 * 1024 + 1, &memory) == G2D_INVALID && allocations.empty());
    for (uint32_t bytes : {1U, 4096U, 4097U, 65536U, 4U * 1024 * 1024, 4U * 1024 * 1024 + 1, 32U * 1024 * 1024})
    {
        assert(gpu::svga_memory_allocate(bytes, &memory) == G2D_OK);
        const uint32_t pages = (bytes + 4095) / 4096;
        assert(memory.bytes == bytes && memory.data.bytes >= bytes);
        assert(memory.depth == (pages == 1 ? 0U : pages <= 1024 ? 1U : 2U));
        for (uint32_t page = 0; page < pages; ++page)
        {
            uint32_t pfn = memory.root_pfn;
            if (memory.depth == 2) pfn = read_pfn(pfn, page / 1024);
            if (memory.depth) pfn = read_pfn(pfn, page % 1024);
            assert((uint64_t(pfn) << 12) == memory.data.physical + uint64_t(page) * 4096);
        }
        if (memory.depth && (pages % 1024))
        {
            const uint32_t leaf = memory.depth == 2 ? read_pfn(memory.root_pfn, (pages - 1) / 1024) : memory.root_pfn;
            assert(read_pfn(leaf, pages % 1024) == 0);
        }
        assert(gpu::svga_memory_allocate(bytes, &memory) == G2D_INVALID);
        gpu::svga_memory_release(&memory);
        assert(allocations.empty() && memory.data.data == nullptr && memory.root_pfn == 0);
    }
    for (int fail = 0; fail < 2; ++fail)
    {
        fail_after = fail;
        assert(gpu::svga_memory_allocate(4 * 1024 * 1024 + 1, &memory) == G2D_NO_MEMORY);
        assert(allocations.empty() && !memory.data.data && !memory.tables.data);
    }
    gpu::svga_memory_release(&memory);
    std::puts("SVGA MOB memory: page walks, level boundaries, private DMA and allocation rollback passed");
}
