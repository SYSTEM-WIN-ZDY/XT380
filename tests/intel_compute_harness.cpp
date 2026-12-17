// Consume the original Haswell state builder through independent wire checks.
// Native EU arithmetic is checked separately after Intel IGA byte decoding.
#include "../kmod/gpu/intel/intel_compute.h"
#include "../kmod/gpu/intel/intel_pixel_programs.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>

namespace {
uint32_t buffer_bytes(const uint32_t *surface)
{
    assert(surface[0] == ((4U << 29) | (0x1ffU << 18)));
    assert(!(surface[3] & 0x1fffff)); // Linear raw byte buffer has a pitch of one, no sampler metadata.
    return ((surface[2] & 0x7f) | (((surface[2] >> 16) & 0x3fff) << 7) | (((surface[3] >> 21) & 0x3ff) << 21)) + 1;
}

void dispatch_states(uint32_t max_threads)
{
    alignas(64) std::array<uint32_t, 1024> page{};
    std::array<uint32_t, 128>              stream{};
    const gpu::IntelComputeStorage         heap{0x09000000, 4096, page.data()};
    const gpu::IntelLinearSurface          source{0x0a000000, 4096, 23, 17, 128, G2D_BGRA8888};
    const gpu::IntelLinearSurface          target{0x0b000000, 8192, 37, 19, 192, G2D_RGBA8888};
    const G2DRect                          rect{2, 3, 19, 11};
    for (uint32_t mode = 0; mode < 7; ++mode)
    {
        page.fill(0xa5a5a5a5);
        stream.fill(0x5a5a5a5a);
        uint32_t                      count = 999;
        const gpu::IntelPixelDispatch dispatch{
            mode < 4 ? G2D_OP_COMPOSITE : G2D_OP_BLIT, mode < 4 ? mode : mode - 4, target, source, rect, 7, 5, 123};
        assert(gpu::intel_haswell_compute(heap, dispatch, stream.data(), stream.size(), &count, max_threads) == G2D_OK);
        assert(count < stream.size() && !(count & 1));
        assert(stream[count] == 0x5a5a5a5a); // No writes outside the admitted immutable batch.
        assert(page[0] == 0x400 && page[1] == (1U << 18));
        assert(page[2] == 0 && page[3] == (0x80 | 3) && page[4] == (1U << 16));
        assert(page[5] == 1 && page[6] == 0 && page[7] == 0);
        assert(page[0x40 / 4] == source.pitch && page[0x44 / 4] == 3 * source.pitch + 2 * 4);
        assert(page[0x48 / 4] == target.pitch && page[0x4c / 4] == 5 * target.pitch + 7 * 4);
        assert(page[0x50 / 4] == 19 && page[0x54 / 4] == 11 && page[0x58 / 4] == 1 && page[0x5c / 4] == 123);
        assert(page[0x80 / 4] == 0x100 && page[0x84 / 4] == 0x140 && page[0x88 / 4] == 0x140);
        assert(buffer_bytes(page.data() + 0x100 / 4) == source.bytes);
        assert(buffer_bytes(page.data() + 0x140 / 4) == target.bytes);
        assert(page[0x104 / 4] == source.address && page[0x144 / 4] == target.address);
        const uint32_t *binary;
        switch (mode)
        {
        case 0: binary = gpu::kIntelPixel_haswell_source_over; break;
        case 1: binary = gpu::kIntelPixel_haswell_sheet; break;
        case 2: binary = gpu::kIntelPixel_haswell_coverage; break;
        case 3: binary = gpu::kIntelPixel_haswell_peek; break;
        case 4: binary = gpu::kIntelPixel_haswell_copy; break;
        case 5: binary = gpu::kIntelPixel_haswell_alpha_test; break;
        default: binary = gpu::kIntelPixel_haswell_rgb_zero_alpha; break;
        }
        assert(std::memcmp(page.data() + 0x400 / 4, binary, 64) == 0);
        uint32_t position = 0, pipe_controls = 0, states = 0, curbes = 0, descriptors = 0, walkers = 0;
        bool     gpgpu = false, vfe = false;
        while (position < count)
        {
            const uint32_t header = stream[position];
            if (!header)
            {
                ++position;
                continue;
            }
            if (header == 0x69040002)
            {
                gpgpu = true;
                ++position;
                continue;
            }
            const uint32_t length = (header & 255) + 2;
            assert(position + length <= count);
            if ((header & 0xffff0000) == 0x7a000000)
            {
                assert(length == 5);
                const uint32_t flags = stream[position + 1];
                if (pipe_controls != 1)
                    assert((flags & ((1U << 20) | (1U << 12) | (1U << 5) | 1)) ==
                           ((1U << 20) | (1U << 12) | (1U << 5) | 1));
                else
                    assert(flags == ((1U << 11) | (1U << 10) | (1U << 4) | (1U << 3) | (1U << 2)));
                ++pipe_controls;
            }
            else if (header == 0x79190001)
            {
                assert(length == 3 && stream[position + 1] == 0x60 && stream[position + 2] == 0);
            }
            else if ((header & 0xffff0000) == 0x61010000)
            {
                assert(gpgpu && length == 10);
                for (uint32_t i = 1; i <= 5; ++i)
                    assert(stream[position + i] == (heap.address | 1));
                assert(stream[position + 6] == ((heap.address + 4096) | 1));
                assert(stream[position + 9] == (heap.address | 1));
                ++states;
            }
            else if ((header & 0xffff0000) == 0x70000000)
            {
                assert(gpgpu && length == 8 && !vfe);
                assert(stream[position + 1] == 0 && stream[position + 2] == (((max_threads - 1) << 16) | 0x44));
                assert(stream[position + 4] == 1 && stream[position + 5] == (1U << 31));
                vfe = true;
            }
            else if ((header & 0xffff0000) == 0x70010000)
            {
                assert(vfe && length == 4 && stream[position + 2] == 32 && stream[position + 3] == 0x40);
                ++curbes;
            }
            else if ((header & 0xffff0000) == 0x70020000)
            {
                assert(vfe && length == 4 && stream[position + 2] == 32 && stream[position + 3] == 0);
                ++descriptors;
            }
            else if ((header & 0xffff0000) == 0x71050000)
            {
                assert(gpgpu && vfe && curbes == 1 && descriptors == 1 && states == 1 && length == 11);
                assert(stream[position + 1] == 0 && stream[position + 2] == 0);
                assert(stream[position + 4] == 3 && stream[position + 6] == 11 && stream[position + 8] == 1);
                assert(stream[position + 9] == 0xffffffffU && stream[position + 10] == 0xffffffffU);
                ++walkers;
            }
            else
                assert(header == 0x70040000 && length == 2);
            position += length;
        }
        assert(pipe_controls == 3 && states == 1 && curbes == 1 && descriptors == 1 && walkers == 1);
    }
}

void atomic_rejection()
{
    alignas(64) std::array<uint32_t, 1024> page;
    std::array<uint32_t, 128>              words;
    for (uint32_t variant = 0; variant < 16; ++variant)
    {
        page.fill(0x7391a6fe);
        words.fill(0x3615b7de);
        const auto               before_page  = page;
        const auto               before_words = words;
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
        uint32_t count = 777, capacity = words.size(), max_threads = 140;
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
        case 11: capacity = 1; break;
        case 12: heap.address = dispatch.src.address; break;
        case 13: max_threads = 0; break;
        case 14: max_threads = 281; break;
        case 15: max_threads = 65536; break;
        }
        assert(gpu::intel_haswell_compute(heap, dispatch, words.data(), capacity, &count, max_threads) != G2D_OK);
        assert(count == 777 && page == before_page && words == before_words);
    }
    uint32_t fence[6]{};
    assert(gpu::intel_haswell_render_fence(0x09001000, 0x123456789abcdef0ULL, fence, 6) == G2D_OK);
    assert(fence[0] == 0x7a000003 && fence[2] == 0x09001000 && fence[3] == 0x9abcdef0 && fence[4] == 0x12345678 &&
           fence[5] == 0);
    assert((fence[1] & ((1U << 24) | (1U << 20) | (1U << 18) | (1U << 14) | (1U << 5))) ==
           ((1U << 24) | (1U << 20) | (1U << 18) | (1U << 14) | (1U << 5)));
}

void fill_without_source()
{
    alignas(64) std::array<uint32_t, 1024> page{};
    std::array<uint32_t, 128>              words{};
    const gpu::IntelComputeStorage         heap{0x09000000, 4096, page.data()};
    for (uint32_t format : {uint32_t(G2D_RGBA8888), uint32_t(G2D_BGRA8888)})
    {
        const gpu::IntelPixelDispatch dispatch{
            G2D_OP_FILL, 0, {0x0b000000, 8192, 37, 19, 192, format},
              {},
              {0, 0, 19, 11},
              7, 5, 0, {207, 51, 99, 128}
        };
        uint32_t count{};
        assert(gpu::intel_haswell_compute(heap, dispatch, words.data(), words.size(), &count, 140) == G2D_OK);
        assert(count && !(count & 1));
        assert(page[0x40 / 4] == 0 && page[0x44 / 4] == 0);
        assert(page[0x48 / 4] == 192 && page[0x4c / 4] == 5 * 192 + 7 * 4);
        assert(page[0x58 / 4] == 0);
        assert(page[0x5c / 4] == (format == G2D_RGBA8888 ? 0x806333cfU : 0x80cf3363U));
        assert(std::memcmp(page.data() + 0x400 / 4, gpu::kIntelPixel_haswell_fill,
                           sizeof(gpu::kIntelPixel_haswell_fill)) == 0);
    }
}
} // namespace

int main()
{
    for (const uint32_t max_threads : {1U, 70U, 140U, 280U})
        dispatch_states(max_threads);
    fill_without_source();
    atomic_rejection();
    std::puts(
        "Haswell compute state: private RAW buffers, CURBE, native EU code, walker and cache/fence wire checks passed");
}
