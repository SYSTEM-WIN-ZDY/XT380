// Independent SKL PRM wire consumer. Native EU arithmetic is separately checked
// by decoding the stored Gen9 program bytes with Intel IGA.
#include "../kmod/gpu/intel/intel_pixel_programs.h"
#include "../kmod/gpu/intel/intel_skylake_compute.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>

namespace {
struct Program
{
    const uint32_t *data;
    uint32_t        bytes;
};

template <uint32_t N>
constexpr Program binary(const uint32_t (&data)[N])
{
    return {data, N * 4};
}

const Program programs[]{binary(gpu::kIntelPixel_skylake_source_over),    binary(gpu::kIntelPixel_skylake_sheet),
                         binary(gpu::kIntelPixel_skylake_coverage),       binary(gpu::kIntelPixel_skylake_peek),
                         binary(gpu::kIntelPixel_skylake_copy),           binary(gpu::kIntelPixel_skylake_alpha_test),
                         binary(gpu::kIntelPixel_skylake_rgb_zero_alpha), binary(gpu::kIntelPixel_skylake_fill)};

void raw_buffer(const uint32_t *state, const gpu::IntelLinearSurface &surface)
{
    assert(state[0] == ((4U << 29) | (0x1ffU << 18)) && state[1] == (2U << 24));
    const uint64_t bytes = (state[2] & 127) | (((state[2] >> 16) & 0x3fff) << 7) | (uint64_t(state[3] >> 21) << 21);
    assert(bytes + 1 == surface.bytes && !(state[3] & 0x1fffff));
    assert(state[8] == surface.address && state[9] == 0);
    for (uint32_t i : {4, 5, 6, 7, 10, 11, 12, 13, 14, 15})
        assert(state[i] == 0); // Compression, auxiliary, multisample and sampler state all disabled.
}

void consume(const uint32_t *stream, uint32_t count, const gpu::IntelComputeStorage &heap,
             const gpu::IntelPixelDispatch &dispatch, uint32_t slot = 0)
{
    uint32_t position = 0, pipeline = slot ? 2 : 99, sba = slot ? 1 : 0, vfe = slot ? 1 : 0;
    uint32_t curbe = 0, id = 0, walkers = 0, flush = 0;
    bool     cc_cleared = false, pool_disabled = false;
    while (position < count)
    {
        const uint32_t *packet = stream + position;
        const uint32_t  header = packet[0];
        if (!header)
        {
            ++position;
            continue;
        }
        if ((header & 0xffff0000) == 0x69040000)
        {
            assert((header & 0x300) == 0x300 && flush >= 2);
            pipeline = header & 3;
            if (pipeline == 2) assert(cc_cleared && pool_disabled);
            ++position;
            continue;
        }
        const uint32_t length = (header & 255) + 2;
        assert(position + length <= count);
        switch (header & 0xffff0000)
        {
        case 0x7a000000:
            assert(length == 6);
            assert(!(packet[1] & ((1U << 14) | (1U << 4)))); // No post-sync or unsupported VF invalidation.
            for (uint32_t i = 2; i < 6; ++i)
                assert(packet[i] == 0);
            ++flush;
            break;
        case 0x780e0000:
            assert(pipeline == 0 && length == 2 && packet[1] == 0);
            cc_cleared = true;
            break;
        case 0x79190000:
            assert(pipeline == 0 && length == 4 && packet[1] == 2 && packet[2] == 0 && packet[3] == 0);
            pool_disabled = true;
            break;
        case 0x61010000:
            assert(!slot && pipeline == 2 && length == 19);
            for (uint32_t low : {1, 4, 6, 8, 10, 16})
            {
                assert(packet[low] == (heap.address | 0x21));
                assert(packet[low + 1] == 0);
            }
            assert(packet[3] == (2U << 16));
            for (uint32_t i = 12; i < 16; ++i)
                assert(packet[i] == (heap.bytes | 1)); // Four bounded, shared heap limits.
            assert(packet[18] == 0);
            ++sba;
            break;
        case 0x70000000:
            assert(!slot && pipeline == 2 && sba == 1 && length == 9);
            assert(packet[1] == 0 && packet[2] == 0 && packet[3] == ((167U << 16) | (1U << 8)));
            assert(packet[4] == 0 && packet[5] == 2 && packet[6] == 0 && packet[7] == 0 && packet[8] == 0);
            ++vfe;
            break;
        case 0x70010000:
            assert(vfe == 1 && length == 4 && packet[1] == 0 && packet[2] == 64 &&
                   packet[3] == slot * 4096 + 0x40);
            ++curbe;
            break;
        case 0x70020000:
            assert(vfe == 1 && length == 4 && packet[1] == 0 && packet[2] == 32 && packet[3] == slot * 4096);
            ++id;
            break;
        case 0x71050000:
            assert(pipeline == 2 && sba == 1 && vfe == 1 && curbe == 1 && id == 1 && length == 15);
            for (uint32_t i : {1, 2, 3, 4, 5, 6, 8, 9, 11})
                assert(packet[i] == 0);
            assert(packet[7] == (dispatch.rect.width + 7) / 8 && packet[10] == dispatch.rect.height);
            assert(packet[12] == 1 && packet[13] == 255 && packet[14] == 255);
            ++walkers;
            break;
        default: assert(header == 0x70040000 && length == 2 && packet[1] == 0); break;
        }
        position += length;
    }
    assert(position == count && pipeline == 2 && sba == 1 && walkers == 1 && flush == (slot ? 3U : 6U));
}

void shared_state()
{
    alignas(64) std::array<uint32_t, 16 * 1024> pages;
    std::array<uint32_t, 128> words;
    const gpu::IntelLinearSurface src{0x0a000000, 4096, 23, 17, 128, G2D_BGRA8888};
    const gpu::IntelLinearSurface dst{0x0b000000, 8192, 37, 19, 192, G2D_RGBA8888};
    for (unsigned size : {1U, 3U, 16U})
    {
        pages.fill(0x89abcdef);
        const gpu::IntelComputeStorage heap{0x09000000, size * 4096, pages.data()};
        uint32_t total_words = 0, standalone_words = 0;
        for (unsigned slot = 0; slot < size; ++slot)
        {
            const gpu::IntelPixelDispatch dispatch{G2D_OP_COMPOSITE, slot % 4, dst, src,
                                                   {2, 3, 19, 11}, 7, 5, 123};
            const auto before = pages;
            words.fill(0x76543210);
            uint32_t count = 0;
            assert(gpu::intel_skylake_compute(heap, dispatch, words.data(), words.size(), &count, slot) == G2D_OK);
            consume(words.data(), count, heap, dispatch, slot);
            total_words += count;
            if (!slot) standalone_words = count;
            for (unsigned word = 0; word < pages.size(); ++word)
                if (word / 1024 != slot) assert(pages[word] == before[word]);
            for (unsigned word = count; word < words.size(); ++word) assert(words[word] == 0x76543210);
            const auto *page = pages.data() + slot * 1024;
            assert(page[0] == slot * 4096 + 0x400);
            assert(page[4] == ((slot * 4096 + 0x80) | 3));
            assert(!(page[4] & 0xffff0000U)); // Binding table offset must fit bits 15:5.
            assert(page[32] == slot * 4096 + 0x100 && page[33] == slot * 4096 + 0x140);
            assert(std::memcmp(page + 256, programs[slot % 4].data, programs[slot % 4].bytes) == 0);
        }
        if (size > 1) assert(total_words < standalone_words * size * 3 / 4);
        if (size == 16) assert(total_words < standalone_words * size * 3 / 5);
        std::printf("Shared compute state: %u draws, %u versus %u command DWords\n", size, total_words,
                    standalone_words * size);
    }
    for (unsigned variant = 0; variant < 4; ++variant)
    {
        pages.fill(0x89abcdef);
        words.fill(0x76543210);
        gpu::IntelComputeStorage heap{0x09000000, 65536, pages.data()};
        gpu::IntelPixelDispatch dispatch{G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, dst, src,
                                         {2, 3, 19, 11}, 7, 5, 123};
        unsigned slot = 1;
        if (variant == 0) slot = 16;
        if (variant == 1) heap.bytes = 4096;
        if (variant == 2) dispatch.src.address = heap.address + 32768;
        if (variant == 3) heap.address = 0xffff1000;
        const auto before = pages;
        const auto before_words = words;
        uint32_t count = 777;
        assert(gpu::intel_skylake_compute(heap, dispatch, words.data(), words.size(), &count, slot) < G2D_OK);
        assert(pages == before && words == before_words && count == 777);
    }
}

void dispatches()
{
    alignas(64) std::array<uint32_t, 1024> page{};
    std::array<uint32_t, 128>              words{};
    const gpu::IntelComputeStorage         heap{0x09000000, 4096, page.data()};
    const gpu::IntelLinearSurface          source{0x0a000000, 4096, 23, 17, 128, G2D_BGRA8888};
    const gpu::IntelLinearSurface          target{0x0b000000, 8192, 37, 19, 192, G2D_RGBA8888};
    for (uint32_t mode = 0; mode < 8; ++mode)
    {
        const bool fill = mode == 7;
        for (uint32_t format : {uint32_t(G2D_RGBA8888), uint32_t(G2D_BGRA8888)})
        {
            page.fill(0xa5a5a5a5);
            words.fill(0x5a5a5a5a);
            gpu::IntelPixelDispatch dispatch{
                fill       ? G2D_OP_FILL
                : mode < 4 ? G2D_OP_COMPOSITE
                           : G2D_OP_BLIT,
                fill       ? 0
                : mode < 4 ? mode
                           : mode - 4,
                target,
                fill ? gpu::IntelLinearSurface{}
                  : source,
                {fill ? 0 : 2, fill ? 0 : 3, 19, 11},
                7,
                5,
                123,
                {207, 51, 99, 128}
            };
            dispatch.dst.format = format;
            uint32_t count      = 999;
            assert(gpu::intel_skylake_compute(heap, dispatch, words.data(), words.size(), &count) == G2D_OK);
            assert(count < words.size() && !(count & 1) && words[count] == 0x5a5a5a5a);
            consume(words.data(), count, heap, dispatch);
            assert(page[0] == 0x400 && page[1] == 0 && page[2] == (1U << 18) && page[3] == 0);
            assert(page[4] == 0x83 && page[5] == (1U << 16) && page[6] == 1 && page[7] == 0);
            const uint32_t *params = page.data() + 16;
            assert(params[0] == (fill ? 0 : source.pitch) && params[1] == (fill ? 0 : 3 * source.pitch + 8));
            assert(params[2] == target.pitch && params[3] == 5 * target.pitch + 28);
            assert(params[4] == 19 && params[5] == 11 && params[6] == uint32_t(!fill && source.format != format));
            const uint32_t color = format == G2D_RGBA8888 ? 0x806333cfU : 0x80cf3363U;
            assert(params[7] == (fill ? color : 123));
            for (uint32_t i = 24; i < 32; ++i)
                assert(page[i] == 0); // The mandatory second CURBE GRF contains no stale state.
            assert(page[32] == 0x100 && page[33] == 0x140 && page[34] == 0x140);
            raw_buffer(page.data() + 64, fill ? dispatch.dst : source);
            raw_buffer(page.data() + 80, dispatch.dst);
            assert(std::memcmp(page.data() + 256, programs[mode].data, programs[mode].bytes) == 0);
            for (uint32_t i = 256 + programs[mode].bytes / 4; i < page.size(); ++i)
                assert(page[i] == 0);
        }
    }
}

void rejection_and_fences()
{
    alignas(64) std::array<uint32_t, 1024> page;
    std::array<uint32_t, 128>              words;
    for (uint32_t variant = 0; variant < 20; ++variant)
    {
        page.fill(0x7391a6fe);
        words.fill(0x3615b7de);
        const auto               original_page  = page;
        const auto               original_words = words;
        gpu::IntelComputeStorage heap{0x09000000, 4096, page.data()};
        gpu::IntelPixelDispatch  dispatch{
            G2D_OP_COMPOSITE,
            G2D_BLEND_SOURCE_OVER,
             {0x0b000000, 8192, 37, 19, 192, G2D_RGBA8888},
             {0x0a000000, 4096, 23, 17, 128, G2D_BGRA8888},
             {2, 3, 19, 11},
            7,
            5,
            123
        };
        uint32_t count = 777, capacity = words.size();
        switch (variant)
        {
        case 0: heap.address += 64; break;
        case 1: heap.bytes = 4095; break;
        case 2: heap.address = 0xfffff000; break;
        case 3: dispatch.src.address = dispatch.dst.address; break;
        case 4: dispatch.rect.x = -1; break;
        case 5: dispatch.rect.width = 100; break;
        case 6: dispatch.dst_x = 100; break;
        case 7: dispatch.mode = 99; break;
        case 8: dispatch.type = G2D_OP_FILL; break;
        case 9: dispatch.src.bytes = 100; break;
        case 10: dispatch.alpha_threshold = 256; break;
        case 11: capacity = 99; break;
        case 12: heap.address = dispatch.src.address; break;
        case 13: dispatch.dst.address = (1ULL << 32) - 4096; break;
        case 14: dispatch.src.pitch = 4; break;
        case 15: dispatch.dst.height = 0; break;
        case 16: dispatch.rect.width = 0; break;
        case 17: heap.data = words.data(); break;
        case 18: heap.data = nullptr; break;
        case 19: dispatch.dst.bytes = 32U * 1024 * 1024 + 4; break;
        }
        assert(gpu::intel_skylake_compute(heap, dispatch, words.data(), capacity, &count) != G2D_OK);
        assert(count == 777 && page == original_page && words == original_words);
    }
    uint32_t fence[12]{};
    assert(gpu::intel_skylake_render_fence(0x09001000, 0x123456789abcdef0ULL, fence, 12) == G2D_OK);
    assert(fence[0] == 0x7a000004 && fence[6] == 0x7a000004);
    assert(fence[8] == 0x09001000 && fence[9] == 0 && fence[10] == 0x9abcdef0 && fence[11] == 0x12345678);
    assert(fence[1] & (1U << 20)); // Separate pre-stall before the post-sync GPGPU packet.
    assert((fence[7] & ((1U << 24) | (1U << 20) | (1U << 18) | (1U << 14) | (1U << 5))) ==
           ((1U << 24) | (1U << 20) | (1U << 18) | (1U << 14) | (1U << 5)));
    const auto before = std::array<uint32_t, 12>{fence[0], fence[1], fence[2], fence[3], fence[4],  fence[5],
                                                 fence[6], fence[7], fence[8], fence[9], fence[10], fence[11]};
    assert(gpu::intel_skylake_render_fence(0x09001001, 1, fence, 12) == G2D_INVALID);
    assert(gpu::intel_skylake_render_fence(0x09001000, 1, fence, 11) == G2D_NO_MEMORY);
    assert(std::memcmp(fence, before.data(), sizeof(fence)) == 0);
}
} // namespace

int main()
{
    dispatches();
    shared_state();
    rejection_and_fences();
    std::puts("Skylake compute: eight native programs, Gen9 state layouts, heap bounds, cache/fence wire and atomic "
              "rejection passed");
}
