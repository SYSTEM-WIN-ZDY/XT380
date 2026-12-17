#include <graphics/pixel_publish.h>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

static void pixels()
{
    unsigned cases = 0;
    for (uint32_t format : {G2D_RGBA8888, G2D_BGRA8888})
        for (uint32_t width :
             {1U, 2U, 3U, 4U, 5U, 7U, 8U, 9U, 15U, 16U, 17U, 31U, 32U, 33U, 63U, 64U, 65U, 1919U, 1920U, 1921U})
            for (uint32_t height : {1U, 2U, 5U, 17U})
                for (bool partial : {false, true})
                {
                    const uint64_t       source_pitch = width * 4 + 7, target_pitch = width * 4 + 11;
                    const uint32_t       offset = 1 + (width + height) % 15;
                    std::vector<uint8_t> input(source_pitch * height + 64), actual(target_pitch * height + 64, 0xcd);
                    auto                 expected = actual;
                    for (size_t i = 0; i < input.size(); ++i)
                        input[i] = uint8_t(i * 37 + i / 17);
                    const auto           unchanged = input;
                    const G2DSurfaceDesc src{width, height, source_pitch, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
                    const G2DSurfaceDesc dst{width, height, target_pitch, format, G2D_ALPHA_OPAQUE};
                    const G2DSurfaceView source{src, input.data() + offset, source_pitch * height, G2D_ACCESS_READ};
                    G2DSurfaceView       target{dst, actual.data() + offset, target_pitch * height, G2D_ACCESS_WRITE};
                    G2DSurfaceView reference{dst, expected.data() + offset, target_pitch * height, G2D_ACCESS_WRITE};
                    const int32_t  x = partial && width > 5 ? 3 : 0, y = partial && height > 2 ? 1 : 0;
                    const G2DRect  area{x, y, width - x - uint32_t(partial && width > 1),
                                       height - y - uint32_t(partial && height > 1)};
                    assert(g2d_blit(&reference, x, y, &source, &area,
                                    format == G2D_RGBA8888 ? G2D_COPY_RGBA : G2D_COPY_RGB_ZERO_ALPHA, 0) == G2D_OK);
                    assert(gpu::publish_rgba_pixels(target, source, area) == G2D_OK);
                    assert(actual == expected && input == unchanged);
                    ++cases;
                }
    std::printf("Publish pixels: %u RGBA/BGRX cases, unaligned rows, tails, alpha, padding and damage guards PASS\n",
                cases);
}

static void admission()
{
    uint8_t input[256]{}, output[256];
    std::memset(output, 0xcd, sizeof(output));
    const auto           untouched = std::vector<uint8_t>(output, output + sizeof(output));
    const G2DSurfaceDesc desc{8, 8, 32, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    G2DSurfaceView       source{desc, input, sizeof(input), G2D_ACCESS_READ};
    G2DSurfaceView       target{desc, output, sizeof(output), G2D_ACCESS_WRITE};
    const G2DRect        full{0, 0, 8, 8};
    auto                 alias = source;
    alias.access               = G2D_ACCESS_WRITE;
    assert(gpu::publish_rgba_pixels(alias, source, full) == G2D_UNSUPPORTED);
    assert(gpu::publish_rgba_pixels(target, source, {-1, 0, 4, 4}) == G2D_UNSUPPORTED);
    assert(gpu::publish_rgba_pixels(target, source, {0, 0, 9, 8}) == G2D_UNSUPPORTED);
    assert(gpu::publish_rgba_pixels(target, source, {0, 0, 0, 0}) == G2D_OK);
    auto invalid   = source;
    invalid.access = G2D_ACCESS_WRITE;
    assert(gpu::publish_rgba_pixels(target, invalid, full) == G2D_INVALID);
    invalid       = source;
    invalid.bytes = 1;
    assert(gpu::publish_rgba_pixels(target, invalid, full) == G2D_INVALID);
    invalid                   = source;
    invalid.desc.stride_bytes = 1;
    assert(gpu::publish_rgba_pixels(target, invalid, full) == G2D_INVALID);
    invalid             = source;
    invalid.desc.format = G2D_BGRA8888;
    assert(gpu::publish_rgba_pixels(target, invalid, full) == G2D_UNSUPPORTED);
    invalid       = source;
    invalid.bytes = ~uint64_t(0);
    assert(gpu::publish_rgba_pixels(target, invalid, full) == G2D_INVALID);
    assert(std::vector<uint8_t>(output, output + sizeof(output)) == untouched);
}

static void benchmark()
{
    constexpr uint32_t   width = 1920, height = 1080, frames = 24;
    std::vector<uint8_t> input(width * height * 4), actual(input.size()), expected(input.size());
    for (size_t i = 0; i < input.size(); ++i)
        input[i] = uint8_t(i * 37 + i / 17);
    const G2DSurfaceDesc src{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc dst{width, height, width * 4, G2D_BGRA8888, G2D_ALPHA_OPAQUE};
    const G2DSurfaceView source{src, input.data(), input.size(), G2D_ACCESS_READ};
    G2DSurfaceView       target{dst, actual.data(), actual.size(), G2D_ACCESS_WRITE};
    G2DSurfaceView       reference{dst, expected.data(), expected.size(), G2D_ACCESS_WRITE};
    const G2DRect        full{0, 0, width, height};
    const auto           measure = [&](bool packed) {
        const auto began = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < frames; ++i)
        {
            const auto result = packed ? gpu::publish_rgba_pixels(target, source, full)
                                                 : g2d_blit(&reference, 0, 0, &source, &full, G2D_COPY_RGB_ZERO_ALPHA, 0);
            assert(result == G2D_OK);
        }
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count();
    };
    const auto generic_ns = measure(false), packed_ns = measure(true);
    assert(actual == expected);
    std::printf("PUBLISH_BENCH frames=%u pixels=%u generic_ns=%lld packed_ns=%lld exact=1\n", frames, width * height,
                (long long)generic_ns, (long long)packed_ns);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !std::strcmp(argv[1], "--benchmark"))
        benchmark();
    else
    {
        pixels();
        admission();
    }
}
