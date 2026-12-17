#include <algorithm>
#include <array>
#include <cassert>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <graphics/accel2d.h>
#include <thread>
#include <vector>

#include "internal.h"

static int       fail_after = -1;
static unsigned  allocation_calls, free_calls;
extern "C" void *__real_malloc(size_t);
extern "C" void  __real_free(void *);

extern "C" void *__wrap_malloc(size_t bytes)
{
    ++allocation_calls;
    if (fail_after == 0) return nullptr;
    if (fail_after > 0) --fail_after;
    return __real_malloc(bytes);
}

extern "C" void __wrap_free(void *pointer)
{
    ++free_calls;
    __real_free(pointer);
}

static uint32_t random_state = 0x18c64a29;
static uint32_t random_number()
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

static G2DColor random_color()
{
    return {(uint8_t)random_number(), (uint8_t)random_number(), (uint8_t)random_number(), (uint8_t)random_number()};
}

static bool equal(G2DColor first, G2DColor second)
{
    return first.r == second.r && first.g == second.g && first.b == second.b && first.a == second.a;
}

// Frozen pre-migration integer LCD_AlphaBlend, with its exact division boundaries.
static G2DColor old_lcd(G2DColor fg, G2DColor bg, uint8_t coverage)
{
    uint32_t src_alpha = ((uint32_t)fg.a * coverage + 127) / 255;
    uint32_t dst_alpha = bg.a;
    if (src_alpha == 0) return bg;
    if (src_alpha == 255) return fg;
    uint32_t inv_alpha = 255 - src_alpha;
    uint32_t out_alpha = src_alpha + (dst_alpha * inv_alpha + 127) / 255;
    if (out_alpha == 0) return {0, 0, 0, 0};
    return {(uint8_t)(((uint32_t)fg.r * src_alpha + (uint32_t)bg.r * dst_alpha * inv_alpha / 255 + out_alpha / 2) /
                      out_alpha),
            (uint8_t)(((uint32_t)fg.g * src_alpha + (uint32_t)bg.g * dst_alpha * inv_alpha / 255 + out_alpha / 2) /
                      out_alpha),
            (uint8_t)(((uint32_t)fg.b * src_alpha + (uint32_t)bg.b * dst_alpha * inv_alpha / 255 + out_alpha / 2) /
                      out_alpha),
            (uint8_t)out_alpha};
}

static G2DColor reference_blend(G2DColor fg, G2DColor bg, uint32_t mode)
{
    if (mode == G2D_BLEND_SOURCE_OVER) return old_lcd(fg, bg, 255);
    if (mode == G2D_BLEND_LEGACY_COVERAGE) return old_lcd(fg, bg, fg.a);
    if (mode != G2D_BLEND_LEGACY_PEEK)
    {
        if (!fg.a) return bg;
        if (fg.a == 255) return fg;
    }
    return {(uint8_t)((fg.r * fg.a + bg.r * (255 - fg.a)) >> 8), (uint8_t)((fg.g * fg.a + bg.g * (255 - fg.a)) >> 8),
            (uint8_t)((fg.b * fg.a + bg.b * (255 - fg.a)) >> 8), bg.a};
}

struct Image
{
    std::vector<uint8_t> data;
    G2DSurfaceView       view{};

    Image(unsigned width, unsigned height, unsigned padding, unsigned format)
        : data((width * 4 + padding) * height + 2, 0xa5)
    {
        G2DSurfaceDesc desc{width, height, width * 4 + padding, format, G2D_ALPHA_STRAIGHT};
        assert(g2d_surface_wrap(&view, &desc, data.data() + 1, data.size() - 2, G2D_ACCESS_READ_WRITE) == G2D_OK);
    }

    G2DColor get(int x, int y) const
    {
        const uint8_t *p = data.data() + 1 + y * view.desc.stride_bytes + x * 4;
        if (view.desc.format == G2D_RGBA8888) return {p[0], p[1], p[2], p[3]};
        return {p[2], p[1], p[0], p[3]};
    }

    void set(int x, int y, G2DColor color)
    {
        uint8_t *p = data.data() + 1 + y * view.desc.stride_bytes + x * 4;
        p[0]       = view.desc.format == G2D_RGBA8888 ? color.r : color.b;
        p[1]       = color.g;
        p[2]       = view.desc.format == G2D_RGBA8888 ? color.b : color.r;
        p[3]       = color.a;
    }

    void randomize()
    {
        for (unsigned y = 0; y < view.desc.height; ++y)
            for (unsigned x = 0; x < view.desc.width; ++x)
                set(x, y, random_color());
    }
};

static void test_differential_pixels()
{
    for (unsigned iteration = 0; iteration < 6000; ++iteration)
    {
        Image source(8, 6, random_number() % 9, 1 + random_number() % 2);
        Image actual(9, 7, random_number() % 9, 1 + random_number() % 2);
        source.randomize();
        actual.randomize();
        Image expected(9, 7, actual.view.desc.stride_bytes - 36, actual.view.desc.format);
        std::copy(actual.data.begin(), actual.data.end(), expected.data.begin());
        G2DRect  rect{int(random_number() % 19) - 7, int(random_number() % 17) - 6, random_number() % 14,
                     random_number() % 12};
        int      dx = int(random_number() % 19) - 7, dy = int(random_number() % 17) - 6;
        G2DColor color     = random_color();
        unsigned type      = iteration % 3;
        unsigned mode      = type == 1 ? random_number() % 3 : random_number() % 4;
        unsigned threshold = random_number() % 256;
        for (unsigned y = 0; y < rect.height; ++y)
            for (unsigned x = 0; x < rect.width; ++x)
            {
                int sx = rect.x + int(x), sy = rect.y + int(y);
                int tx = type == 0 ? sx : dx + int(x), ty = type == 0 ? sy : dy + int(y);
                if (tx < 0 || ty < 0 || tx >= 9 || ty >= 7) continue;
                if (!type)
                {
                    expected.set(tx, ty, color);
                    continue;
                }
                if (sx < 0 || sy < 0 || sx >= 8 || sy >= 6) continue;
                auto pixel = source.get(sx, sy);
                if (type == 1)
                {
                    if (mode == G2D_COPY_ALPHA_TEST && pixel.a <= threshold) continue;
                    if (mode == G2D_COPY_RGB_ZERO_ALPHA) pixel.a = 0;
                    expected.set(tx, ty, pixel);
                }
                else
                    expected.set(tx, ty, reference_blend(pixel, expected.get(tx, ty), mode));
            }
        unsigned  allocations = allocation_calls;
        G2DStatus status      = type == 0   ? g2d_fill_rect(&actual.view, &rect, color)
                                : type == 1 ? g2d_blit(&actual.view, dx, dy, &source.view, &rect, mode, threshold)
                                            : g2d_composite(&actual.view, dx, dy, &source.view, &rect, mode);
        assert(status == G2D_OK && allocation_calls == allocations);
        assert(actual.data == expected.data); // Includes reserved bytes, row padding and both canaries.
    }
    for (unsigned alpha = 0; alpha != 256; ++alpha)
        for (unsigned coverage = 0; coverage != 256; ++coverage)
        {
            G2DColor fg = random_color(), bg = random_color();
            fg.a = alpha;
            assert(equal(g2d_blend_coverage(fg, bg, coverage), old_lcd(fg, bg, coverage)));
        }
}

static void test_overlap()
{
    for (auto mode : {G2D_COPY_RGBA, G2D_COPY_ALPHA_TEST, G2D_COPY_RGB_ZERO_ALPHA})
        for (int dx = 0; dx < 4; ++dx)
            for (int dy = 0; dy < 4; ++dy)
            {
                Image image(10, 8, 7, G2D_RGBA8888);
                image.randomize();
                std::vector<G2DColor> snapshot;
                for (int y = 0; y < 8; ++y)
                    for (int x = 0; x < 10; ++x)
                        snapshot.push_back(image.get(x, y));
                G2DRect area{2, 2, 6, 4};
                assert(g2d_blit(&image.view, dx, dy, &image.view, &area, mode, 10) == G2D_OK);
                for (int y = 0; y < 8; ++y)
                    for (int x = 0; x < 10; ++x)
                    {
                        auto expected = snapshot[y * 10 + x];
                        if (x >= dx && x < dx + 6 && y >= dy && y < dy + 4)
                        {
                            auto source = snapshot[(y - dy + 2) * 10 + x - dx + 2];
                            if (mode != G2D_COPY_ALPHA_TEST || source.a > 10)
                            {
                                if (mode == G2D_COPY_RGB_ZERO_ALPHA) source.a = 0;
                                expected = source;
                            }
                        }
                        assert(equal(image.get(x, y), expected));
                    }
            }
}

static void test_validation()
{
    Image          image(8, 6, 3, G2D_RGBA8888);
    auto           initial = image.data;
    G2DRect        area{0, 0, 4, 4};
    G2DSurfaceView bad = image.view;
    bad.bytes          = 4;
    assert(g2d_fill_rect(&bad, &area, {}) == G2D_INVALID);
    bad        = image.view;
    bad.access = G2D_ACCESS_READ;
    assert(g2d_fill_rect(&bad, &area, {}) == G2D_INVALID);
    assert(g2d_blit(&image.view, 0, 0, &bad, &area, 300, 0) == G2D_UNSUPPORTED);
    bad                   = image.view;
    bad.desc.stride_bytes = UINT64_MAX;
    assert(g2d_fill_rect(&bad, &area, {}) == G2D_INVALID);
    bad        = image.view;
    bad.pixels = reinterpret_cast<void *>(UINTPTR_MAX - 10);
    assert(g2d_fill_rect(&bad, &area, {}) == G2D_INVALID);
    assert(g2d_composite(&image.view, 0, 0, &image.view, &area, G2D_BLEND_LEGACY_SHEET) == G2D_UNSUPPORTED);
    bad = image.view;
    ++bad.desc.stride_bytes;
    bad.bytes += 6;
    assert(g2d_blit(&image.view, 0, 0, &bad, &area, G2D_COPY_RGBA, 0) == G2D_UNSUPPORTED);
    G2DRect extreme{INT_MIN, INT_MIN, UINT32_MAX, UINT32_MAX};
    assert(g2d_blit(&image.view, INT_MAX, INT_MAX, &image.view, &extreme, G2D_COPY_RGBA, 0) == G2D_OK);
    extreme = {INT_MAX, INT_MAX, UINT32_MAX, UINT32_MAX};
    assert(g2d_fill_rect(&image.view, &extreme, {}) == G2D_OK);
    assert(image.data == initial);
    assert(g2d_execute(nullptr) == G2D_INVALID);
    assert(g2d_surface_wrap(&bad, nullptr, image.data.data(), image.data.size(), G2D_ACCESS_WRITE) == G2D_INVALID);
    assert(!bad.pixels);
}

static void test_surface_leases()
{
    G2DSurfaceDesc desc{8, 6, 40, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    G2DSurface    *surface = nullptr;
    for (int failure = 0; failure != 2; ++failure)
    {
        unsigned frees = free_calls;
        fail_after     = failure;
        assert(g2d_surface_create(&desc, &surface) == G2D_NO_MEMORY && !surface);
        assert(free_calls == frees + unsigned(failure));
    }
    fail_after = -1;
    assert(g2d_surface_create(&desc, &surface) == G2D_OK);
    G2DSurfaceDesc copy{};
    assert(g2d_surface_describe(surface, &copy) == G2D_OK && copy.stride_bytes == 40);
    G2DSurfaceMap first{}, second{}, writer{};
    assert(g2d_cpu_begin(surface, G2D_ACCESS_READ, &first) == G2D_OK);
    assert(g2d_cpu_begin(surface, G2D_ACCESS_READ, &second) == G2D_OK);
    assert(g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &writer) == G2D_BUSY);
    G2DRect area{0, 0, 8, 6};
    assert(g2d_fill_rect(&first.view, &area, {}) == G2D_INVALID);
    for (unsigned byte = 0; byte < first.view.bytes; ++byte)
        assert(static_cast<const uint8_t *>(first.view.pixels)[byte] == 0);
    assert(g2d_cpu_end(&first, nullptr) == G2D_OK);
    assert(g2d_cpu_end(&second, nullptr) == G2D_OK);
    assert(g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &writer) == G2D_OK);
    assert(g2d_cpu_begin(surface, G2D_ACCESS_READ, &first) == G2D_BUSY);
    assert(g2d_fill_rect(&writer.view, &area, {1, 2, 3, 4}) == G2D_OK);
    G2DRect invalid{-1, 0, 1, 1};
    assert(g2d_cpu_end(&writer, &invalid) == G2D_INVALID && writer.surface);
    assert(g2d_cpu_end(&writer, &area) == G2D_OK);
    assert(g2d_surface_content_version(surface) == 2);
    assert(g2d_cpu_end(&writer, nullptr) == G2D_INVALID);
    assert(g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &writer) == G2D_OK);
    G2DRect empty{};
    assert(g2d_cpu_end(&writer, &empty) == G2D_OK && g2d_surface_content_version(surface) == 2);
    // The lease keeps storage alive after its owning reference is dropped.
    assert(g2d_cpu_begin(surface, G2D_ACCESS_READ, &first) == G2D_OK);
    g2d_surface_release(surface);
    assert(static_cast<uint8_t *>(first.view.pixels)[0] == 1);
    assert(g2d_cpu_end(&first, nullptr) == G2D_OK);

    assert(g2d_surface_create(&desc, &surface) == G2D_OK);
    std::array<std::thread, 4> workers;
    for (auto &worker : workers)
        worker = std::thread([surface] {
            for (unsigned index = 0; index != 1000; ++index)
            {
                G2DSurfaceMap map{};
                while (g2d_cpu_begin(surface, G2D_ACCESS_READ_WRITE, &map) == G2D_BUSY)
                    std::this_thread::yield();
                uint32_t count;
                std::memcpy(&count, map.view.pixels, 4);
                ++count;
                std::memcpy(map.view.pixels, &count, 4);
                assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
            }
        });
    for (auto &worker : workers)
        worker.join();
    assert(g2d_surface_content_version(surface) == 4001);
    assert(g2d_cpu_begin(surface, G2D_ACCESS_READ, &first) == G2D_OK);
    uint32_t count;
    std::memcpy(&count, first.view.pixels, 4);
    assert(count == 4000);
    assert(g2d_cpu_end(&first, nullptr) == G2D_OK);
    g2d_surface_release(surface);
}

static void test_surface_damage_history()
{
    const G2DSurfaceDesc desc{40, 30, 160, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    G2DSurface          *surface = nullptr;
    assert(g2d_surface_create(&desc, &surface) == G2D_OK);

    G2DRect damage{};
    assert(!g2d_surface_damage_since(surface, 0, 1, &damage)); // Unknown/new device content must upload fully.
    const G2DRect first{2, 3, 5, 6};
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &map) == G2D_OK);
    std::memset(map.view.pixels, 0x17, map.view.bytes);
    assert(g2d_cpu_end(&map, &first) == G2D_OK);
    assert(g2d_surface_damage_since(surface, 1, 2, &damage));
    assert(damage.x == first.x && damage.y == first.y && damage.width == first.width && damage.height == first.height);

    const G2DRect second{20, 15, 4, 7};
    assert(g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &map) == G2D_OK);
    assert(g2d_cpu_end(&map, &second) == G2D_OK);
    assert(g2d_surface_damage_since(surface, 1, 3, &damage));
    assert(damage.x == 2 && damage.y == 3 && damage.width == 22 && damage.height == 19);

    const uint64_t before_empty = g2d_surface_content_version(surface);
    const G2DRect  empty{};
    assert(g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &map) == G2D_OK);
    assert(g2d_cpu_end(&map, &empty) == G2D_OK);
    assert(g2d_surface_content_version(surface) == before_empty);
    assert(g2d_surface_damage_since(surface, before_empty, before_empty, &damage));
    assert(!damage.width && !damage.height);

    const G2DRect invalid{-1, 0, 1, 1};
    g2d_surface_publish_damage(surface, &invalid);
    assert(g2d_surface_damage_since(surface, before_empty, before_empty + 1, &damage));
    assert(damage.x == 0 && damage.y == 0 && damage.width == desc.width && damage.height == desc.height);

    for (uint32_t index = 0; index < kG2DSurfaceDamageHistory + 1; ++index)
    {
        const G2DRect update{int32_t(index), 0, 1, 1};
        g2d_surface_publish_damage(surface, &update);
    }
    const uint64_t current = g2d_surface_content_version(surface);
    assert(!g2d_surface_damage_since(surface, before_empty + 1, current, &damage));
    assert(g2d_surface_damage_since(surface, before_empty + 2, current, &damage));

    g2d_surface_release(surface);
}

int main()
{
    test_differential_pixels();
    test_overlap();
    test_validation();
    test_surface_leases();
    test_surface_damage_history();
    std::puts("2D CPU differential, overlap, validation, damage and lifetime checks passed");
}
