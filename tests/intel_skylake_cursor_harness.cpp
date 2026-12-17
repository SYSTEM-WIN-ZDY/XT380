// Original register-consumer model: no claim to emulate physical scanout.
#include "../kmod/gpu/intel/intel_skylake_cursor.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

namespace {
std::map<uint64_t, GpuDmaBuffer> dma;
uint64_t                         physical = 0x1400000;
struct Display
{
    std::map<uint32_t, uint32_t>               registers;
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    uint64_t                                   ns{};
    bool                                       stalled{};
    Display()
    {
        registers[0x45400] = 1U << 28;
        registers[0x7027c] = 159U << 16;
        registers[0x70240] = 0x800080a0;
    }
    static uint32_t read(void *context, uint32_t offset)
    {
        auto &d = *static_cast<Display *>(context);
        assert(offset == 0x45400 || (d.registers[0x45400] & (1U << 28)));
        return d.registers[offset];
    }
    static void write(void *context, uint32_t offset, uint32_t value)
    {
        auto &d = *static_cast<Display *>(context);
        // Pointer updates must never submit GT commands, touch the primary
        // surface, shrink its DDB, or enable its lower-power watermarks.
        assert(offset == 0x70080 || offset == 0x70084 || offset == 0x70088 || offset == 0x700a0 || offset == 0x7017c ||
               (offset >= 0x70140 && offset <= 0x7015c) || offset == 0x70168);
        d.writes.emplace_back(offset, value);
        d.registers[offset] = value;
    }
    static uint64_t now(void *context)
    {
        return static_cast<Display *>(context)->ns;
    }
    static void sleep(void *context, uint64_t ns)
    {
        auto          &d    = *static_cast<Display *>(context);
        const uint64_t old  = d.ns;
        d.ns               += ns;
        if (!d.stalled && old / 16666666 != d.ns / 16666666)
        {
            ++d.registers[0x70040];
            d.registers[0x700ac] = d.registers[0x70084];
        }
    }
    gpu::IntelRegisterIo io()
    {
        return {this, read, write, now, sleep};
    }
};
G2DStatus invalidate(void *)
{
    return G2D_OK;
}
void exercise()
{
    std::array<uint64_t, 512> table{};
    gpu::IntelGgtt            arena;
    assert(arena.initialize(gpu::IntelGeneration::Skylake, table.data(), sizeof(table), 0, table.size(), invalidate,
                            nullptr) == G2D_OK);
    Display            d;
    gpu::SkylakeCursor cursor;
    auto               io = d.io();
    d.registers[0x70080]  = 0x27; // A firmware/foreign cursor is not ours to replace.
    assert(cursor.configure(io, arena, 1920, 1080) == G2D_UNSUPPORTED && d.writes.empty() && dma.empty());
    d.registers[0x70080] = 0;
    d.registers[0x7027c] = 891U << 16; // No room; never steal primary buffers.
    assert(cursor.configure(io, arena, 1920, 1080) == G2D_UNSUPPORTED && d.writes.empty());
    d.registers[0x7027c] = 159U << 16;
    assert(cursor.configure(io, arena, 1920, 1080) == G2D_OK && cursor.available());
    assert(d.registers[0x70240] == 0x800080a0 && d.registers[0x7027c] == 159U << 16);
    const auto buffer = d.registers[0x7017c];
    assert((buffer & 1023) > 159 && (buffer >> 16) < 892);
    assert((buffer >> 16) - (buffer & 1023) + 1 > (d.registers[0x70140] & 1023));
    assert(dma.size() == 1);
    const auto memory = dma.begin()->second;
    assert(memory.bytes >= 8U * 65536 + 8192);
    std::array<uint32_t, 6> rgba{0xff123456U, 0xffffffffU, 0xff000000U, 0x00445566U, 0, 0};
    assert(cursor.update(rgba.data(), 3, 2, 20, 30, false) == G2D_OK);
    const uint32_t base = d.registers[0x70084];
    assert(!(base & 65535));
    // Decode actual GGTT entries, including the two required trailing pages.
    for (unsigned i = 0; i < 6; ++i)
        assert(table[base / 4096 + i] & 1);
    auto *image = static_cast<const uint32_t *>(memory.data);
    assert(image[0] == 0xff563412U && image[1] == 0xffffffffU && image[2] == 0xff000000U && image[64] == 0);
    const std::vector<uint8_t> immutable(static_cast<const uint8_t *>(memory.data),
                                         static_cast<const uint8_t *>(memory.data) + 65536);
    d.writes.clear();
    assert(cursor.update(rgba.data(), 3, 2, 21, 31, true) == G2D_OK);
    assert(d.registers[0x70080] == 0x27);
    const uint64_t began = d.ns;
    for (int i = 0; i < 1000; ++i)
        assert(cursor.update(rgba.data(), 3, 2, i, i / 2, true) == G2D_OK);
    assert(d.ns == began && dma.size() == 1); // No queue/fence waits or allocations on motion.
    for (const auto &w : d.writes)
        assert(w.first == 0x70080 || w.first == 0x70084 || w.first == 0x70088);
    assert(cursor.update(rgba.data(), 3, 2, -1, -1, true) == G2D_OK);
    assert(d.registers[0x70088] == 0x80018001U);
    rgba[0] ^= 1;
    assert(cursor.update(rgba.data(), 3, 2, 10, 20, true) == G2D_OK);
    assert(d.registers[0x70084] == base + 65536 && !memcmp(immutable.data(), memory.data, immutable.size()));
    rgba[0] = 0x80112233;
    assert(cursor.update(rgba.data(), 3, 2, 10, 20, true) == G2D_UNSUPPORTED);
    assert(cursor.update(rgba.data(), 65, 2, 10, 20, true) == G2D_UNSUPPORTED);
    d.stalled = true;
    assert(cursor.stop() == G2D_TIMED_OUT && !cursor.available());
    assert(dma.size() == 1 && table[base / 4096] && cursor.configured()); // Timeout pins DMA and PTEs.
    assert(cursor.update(rgba.data(), 3, 2, 20, 30, true) == G2D_BUSY);
    d.stalled = false;
    assert(cursor.stop() == G2D_OK);
    assert(d.registers[0x70080] == 0 && d.registers[0x70084] == 0 && d.registers[0x7017c] == 0);
    assert(d.registers[0x70140] == 0 && d.registers[0x70240] == 0x800080a0);
    assert(arena.close_after_stop() == G2D_OK && dma.empty());
    cursor.close_after_stop();
    assert(!cursor.configured() && cursor.stop() == G2D_OK);
}
} // namespace

extern "C" G2DStatus gpu_dma_allocate(uint64_t bytes, GpuDmaBuffer *out)
{
    constexpr uint64_t alignment = 4096;
    void              *p{};
    if (posix_memalign(&p, alignment, bytes)) return G2D_NO_MEMORY;
    physical            = (physical + alignment - 1) & ~(alignment - 1);
    *out                = {physical, bytes, p};
    physical           += bytes + 4096;
    dma[out->physical]  = *out;
    return G2D_OK;
}
extern "C" void gpu_dma_release(GpuDmaBuffer *memory)
{
    assert(dma.erase(memory->physical));
    free(memory->data);
    *memory = {};
}
void write_serial_fmt(const char *, ...) {}

int main()
{
    exercise();
    puts("PASS native cursor: independent positions, immutable ARGB slots, DDB/WM isolation, negative coordinates, "
         "retirement quarantine");
}
