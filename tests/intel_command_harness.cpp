// Independently decode the PRM wire stream into bounded host memory. This checks
// packet layouts and rejection behavior; it is not Intel device/driver evidence.
#include "../kmod/gpu/intel/intel_command.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
struct Memory
{
    uint64_t             address;
    std::vector<uint8_t> bytes;
};

uint8_t *lookup(std::vector<Memory> &memory, uint64_t address, size_t bytes)
{
    for (auto &allocation : memory)
        if (address >= allocation.address && address - allocation.address <= allocation.bytes.size() &&
            bytes <= allocation.bytes.size() - (address - allocation.address))
            return allocation.bytes.data() + (address - allocation.address);
    assert(false && "command accessed memory outside its private allocation");
    return nullptr;
}

void decode(const uint32_t *words, size_t count, bool wide, std::vector<Memory> &memory)
{
    for (size_t cursor = 0; cursor < count;)
    {
        const uint32_t command = words[cursor];
        if (!command)
        {
            ++cursor;
            continue;
        }
        if (command == 0x05000000)
        {
            for (++cursor; cursor < count; ++cursor)
                assert(!words[cursor]);
            break;
        }
        if ((command >> 29) == 2)
        {
            unsigned opcode = (command >> 22) & 127;
            unsigned length = (command & 255) + 2;
            assert(opcode == 0x50 || opcode == 0x53);
            assert(length == (opcode == 0x50 ? (wide ? 7 : 6) : (wide ? 10 : 8)));
            assert(cursor + length <= count);
            const uint32_t *packet = words + cursor;
            assert((command & 0x00300000) == 0x00300000 && !(command & 0x0000f800));
            assert((packet[1] >> 24) == 3);
            unsigned pitch = packet[1] & 65535;
            unsigned x1 = packet[2] & 65535, y1 = packet[2] >> 16;
            unsigned x2 = packet[3] & 65535, y2 = packet[3] >> 16;
            assert(x2 > x1 && y2 > y1 && x2 <= 32767 && y2 <= 32767);
            uint64_t dst  = packet[4] | (wide ? uint64_t(packet[5]) << 32 : 0);
            unsigned next = wide ? 6 : 5;
            if (opcode == 0x50)
            {
                assert(((packet[1] >> 16) & 255) == 0xf0);
                for (unsigned y = y1; y < y2; ++y)
                    for (unsigned x = x1; x < x2; ++x)
                        std::memcpy(lookup(memory, dst + uint64_t(y) * pitch + x * 4, 4), packet + next, 4);
            }
            else
            {
                assert(((packet[1] >> 16) & 255) == 0xcc);
                unsigned sx = packet[next] & 65535, sy = packet[next] >> 16;
                unsigned source_pitch = packet[next + 1];
                uint64_t src          = packet[next + 2] | (wide ? uint64_t(packet[next + 3]) << 32 : 0);
                for (unsigned y = 0; y < y2 - y1; ++y)
                    for (unsigned x = 0; x < x2 - x1; ++x)
                        std::memcpy(lookup(memory, dst + uint64_t(y1 + y) * pitch + (x1 + x) * 4, 4),
                                    lookup(memory, src + uint64_t(sy + y) * source_pitch + (sx + x) * 4, 4), 4);
            }
            cursor += length;
        }
        else
        {
            assert((command >> 23) == 0x26);
            unsigned length = (command & 63) + 2;
            assert(length == (wide ? 5 : 4) && cursor + length <= count);
            if (command & (1U << 14))
            {
                assert(words[cursor + 1] & 4); // Explicit GGTT, never implicit PPGTT.
                uint64_t addr = (words[cursor + 1] & ~7U) | (wide ? uint64_t(words[cursor + 2]) << 32 : 0);
                assert(!(addr & 63));
                std::memcpy(lookup(memory, addr, 8), words + cursor + (wide ? 3 : 2), 8);
            }
            else
            {
                assert(!(command & (1U << 18))); // TLB invalidation requires a post-sync write.
                for (unsigned i = 1; i < length; ++i)
                    assert(!words[cursor + i]);
            }
            cursor += length;
        }
    }
}

uint32_t random_word(uint32_t &state)
{
    state = state * 1664525U + 1013904223U;
    return state;
}

void differential(gpu::IntelGeneration generation, unsigned format, bool end)
{
    bool                    wide = generation == gpu::IntelGeneration::Skylake;
    uint64_t                base = wide ? 0x123450000000ULL : 0x00200000;
    gpu::IntelLinearSurface src{base, 4096, 19, 11, 88, format};
    gpu::IntelLinearSurface dst{base + 4096, 4096, 23, 17, 112, format};
    std::vector<Memory>     memory{
            {src.address, std::vector<uint8_t>(4096)},
            {dst.address, std::vector<uint8_t>(4096)},
            {base + 8192, std::vector<uint8_t>(4096, 0x5a)}
    };
    for (unsigned i = 0; i < 4096; ++i)
    {
        memory[0].bytes[i] = uint8_t(i * 37 + i / 19);
        memory[1].bytes[i] = uint8_t(i * 13 + 59);
    }
    auto           expected = memory[1].bytes;
    G2DSurfaceView reference{}, input{};
    G2DSurfaceDesc target_desc{dst.width, dst.height, dst.pitch, format, G2D_ALPHA_STRAIGHT};
    G2DSurfaceDesc source_desc{src.width, src.height, src.pitch, format, G2D_ALPHA_STRAIGHT};
    assert(g2d_surface_wrap(&reference, &target_desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE) ==
           G2D_OK);
    assert(g2d_surface_wrap(&input, &source_desc, memory[0].bytes.data(), 4096, G2D_ACCESS_READ) == G2D_OK);
    uint32_t words[4096];
    for (auto &word : words)
        word = 0xdeadbeef;
    gpu::IntelBltEncoder encoder(generation, words, 4096);
    uint32_t             state = 0x91ab3c77;
    for (unsigned i = 0; i < 100; ++i)
    {
        bool     fill  = i & 1;
        unsigned width = 1 + random_word(state) % src.width, height = 1 + random_word(state) % src.height;
        unsigned dx = random_word(state) % (dst.width - width + 1), dy = random_word(state) % (dst.height - height + 1);
        G2DRect  rect{int32_t(random_word(state) % (src.width - width + 1)),
                     int32_t(random_word(state) % (src.height - height + 1)), width, height};
        if (fill)
        {
            rect.x = int32_t(dx);
            rect.y = int32_t(dy);
            G2DColor color{uint8_t(random_word(state)), uint8_t(random_word(state)), uint8_t(random_word(state)),
                           uint8_t(random_word(state))};
            assert(encoder.fill(dst, rect, color) == G2D_OK);
            assert(g2d_fill_rect(&reference, &rect, color) == G2D_OK);
        }
        else
        {
            assert(encoder.copy(dst, dx, dy, src, rect) == G2D_OK);
            assert(g2d_blit(&reference, dx, dy, &input, &rect, G2D_COPY_RGBA, 0) == G2D_OK);
        }
        assert(encoder.blt_barrier() == G2D_OK);
    }
    constexpr uint64_t sequence = 0x0123456789abcdefULL;
    assert(encoder.flush(base + 8192, sequence, true) == G2D_OK);
    assert(encoder.finish(end) == G2D_OK);
    const auto sealed_count = encoder.count();
    assert(encoder.fill(dst, {0, 0, 1, 1}, {}) == G2D_INVALID);
    assert(encoder.copy(dst, 0, 0, src, {0, 0, 1, 1}) == G2D_INVALID);
    assert(encoder.flush(base + 8192, 0, true) == G2D_INVALID);
    assert(encoder.blt_barrier() == G2D_INVALID && encoder.finish(end) == G2D_INVALID);
    assert(encoder.count() == sealed_count);
    assert(!(encoder.count() & 1) && words[encoder.count()] == 0xdeadbeef);
    decode(words, encoder.count(), wide, memory);
    assert(memory[1].bytes == expected); // Includes every padding/untouched byte.
    assert(std::memcmp(memory[2].bytes.data(), &sequence, 8) == 0);
    for (unsigned i = 8; i < 4096; ++i)
        assert(memory[2].bytes[i] == 0x5a);
}

void rejections(gpu::IntelGeneration generation)
{
    gpu::IntelLinearSurface dst{0x00200000, 4096, 16, 16, 64, G2D_RGBA8888};
    gpu::IntelLinearSurface src{0x00300000, 4096, 16, 16, 64, G2D_RGBA8888};
    const G2DRect           full{0, 0, 16, 16};
    uint32_t                words[32];
    for (auto &word : words)
        word = 0x4a5b6c7d;
    auto unchanged = [&] {
        for (uint32_t word : words)
            assert(word == 0x4a5b6c7d);
    };
    gpu::IntelBltEncoder short_buffer(generation, words, 3);
    assert(short_buffer.fill(dst, full, {}) == G2D_NO_MEMORY);
    assert(short_buffer.copy(dst, 0, 0, src, full) == G2D_NO_MEMORY);
    assert(short_buffer.flush(0x400000, 1, false) == G2D_NO_MEMORY);
    assert(short_buffer.blt_barrier() == G2D_NO_MEMORY);
    assert(!short_buffer.count());
    unchanged();
    gpu::IntelBltEncoder encoder(generation, words, 32);
    assert(encoder.copy(dst, 0, 0, dst, full) == G2D_UNSUPPORTED);
    auto alias    = src;
    alias.address = dst.address + 64;
    assert(encoder.copy(dst, 0, 0, alias, full) == G2D_UNSUPPORTED);
    auto converted   = src;
    converted.format = G2D_BGRA8888;
    assert(encoder.copy(dst, 0, 0, converted, full) == G2D_UNSUPPORTED);
    assert(encoder.fill(dst, {-1, 0, 16, 16}, {}) == G2D_INVALID);
    assert(encoder.fill(dst, {0, 0, 17, 16}, {}) == G2D_INVALID);
    assert(encoder.fill(dst, {0, 0, uint32_t(-1), 16}, {}) == G2D_INVALID);
    assert(encoder.copy(dst, uint32_t(-1), 0, src, full) == G2D_INVALID);
    for (unsigned variant = 0; variant < 7; ++variant)
    {
        auto invalid = dst;
        if (variant == 0) invalid.pitch = 32768;
        if (variant == 1) invalid.pitch = 62;
        if (variant == 2) invalid.address += 4;
        if (variant == 3) invalid.height = 32768;
        if (variant == 4) invalid.bytes = 64;
        if (variant == 5) invalid.address = uint64_t(-64);
        if (variant == 6) invalid.bytes = uint64_t(-1);
        assert(encoder.fill(invalid, full, {}) == G2D_INVALID);
    }
    assert(encoder.flush(0x400020, 1, true) == G2D_INVALID);
    assert(encoder.flush(0xfffffffffffffff8ULL, 1, true) == G2D_INVALID);
    if (generation == gpu::IntelGeneration::Haswell)
    {
        auto high    = dst;
        high.address = 1ULL << 32;
        assert(encoder.fill(high, full, {}) == G2D_INVALID);
        assert(encoder.flush(1ULL << 32, 1, false) == G2D_INVALID);
    }
    unchanged();
    assert(!encoder.count());
    gpu::IntelBltEncoder unknown(static_cast<gpu::IntelGeneration>(80), words, 32);
    assert(unknown.fill(dst, full, {}) == G2D_UNSUPPORTED);
    assert(unknown.copy(dst, 0, 0, src, full) == G2D_UNSUPPORTED);
    assert(unknown.flush(0x400000, 1, true) == G2D_UNSUPPORTED);
    assert(unknown.finish(true) == G2D_UNSUPPORTED);
    unchanged();
}
} // namespace

int main()
{
    for (auto generation : {gpu::IntelGeneration::Haswell, gpu::IntelGeneration::Skylake})
    {
        rejections(generation);
        for (unsigned format : {unsigned(G2D_RGBA8888), unsigned(G2D_BGRA8888)})
            for (bool end : {false, true})
                differential(generation, format, end);
    }
    std::puts("Intel PRM encoder: independent wire decode, 800 operations, QWord fences and atomic rejection passed");
}
