#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <graphics/accel2d.h>

struct SHEET_BUFFER
{
    uint8_t r, g, b, a;
};
struct SHEET
{
    void    *buffer;
    uint32_t width, height;
};
struct SHEET_INFO
{
};
struct PixelColor
{
    uint8_t r, g, b;
};
enum class PixelFormat
{
    kRGBR,
    kBGRR
};
struct FrameBufferConfig
{
    uint8_t    *frame_buffer;
    uint32_t    pixels_per_scan_line, horizontal_resolution, vertical_resolution;
    PixelFormat pixel_format;
};
static uint64_t get_physical_memory_offset()
{
    return 0;
}
static bool is_valid_sheet_buffer(const void *pixels)
{
    return pixels != nullptr;
}
#include <accel2d_compat_production.inc>

static SHEET_BUFFER old_lcd(SHEET_BUFFER fg, SHEET_BUFFER bg, uint8_t coverage)
{
    uint32_t alpha = (fg.a * coverage + 127) / 255;
    if (!alpha) return bg;
    if (alpha == 255) return fg;
    uint32_t inverse = 255 - alpha, out = alpha + (bg.a * inverse + 127) / 255;
    return {(uint8_t)((fg.r * alpha + bg.r * bg.a * inverse / 255 + out / 2) / out),
            (uint8_t)((fg.g * alpha + bg.g * bg.a * inverse / 255 + out / 2) / out),
            (uint8_t)((fg.b * alpha + bg.b * bg.a * inverse / 255 + out / 2) / out), (uint8_t)out};
}

int main()
{
    constexpr SHEET_BUFFER       background{21, 45, 78, 113}, foreground{172, 151, 95, 127};
    std::array<SHEET_BUFFER, 48> actual{}, expected{};
    SHEET                        sheet{actual.data(), 8, 6};
    for (int left : {-4, -1, 0, 2, 8, 12})
        for (int top : {-3, 0, 2, 6, 9})
            for (int right : {-4, -1, 0, 2, 8, 12})
                for (int bottom : {-3, 0, 2, 6, 9})
                {
                    actual.fill(background);
                    expected.fill(background);
                    int x1 = std::min(left, right), x2 = std::max(left, right);
                    int y1 = std::min(top, bottom), y2 = std::max(top, bottom);
                    for (int y = 0; y < 6; ++y)
                        for (int x = 0; x < 8; ++x)
                            if (x >= x1 && x <= x2 && y >= y1 && y <= y2) expected[y * 8 + x] = foreground;
                    draw_rect(nullptr, &sheet, left, top, right, bottom, foreground);
                    assert(!std::memcmp(actual.data(), expected.data(), sizeof(actual)));
                }

    std::array<SHEET_BUFFER, 20> source{};
    for (unsigned index = 0; index < source.size(); ++index)
        source[index] = {
            (uint8_t)(index * 11), (uint8_t)(index * 7), 93, std::array<uint8_t, 5>{0, 10, 11, 128, 255}
                    [index % 5]
        };
    for (int dx = -3; dx < 11; ++dx)
        for (int dy = -3; dy < 8; ++dy)
            for (unsigned mode = 0; mode < 3; ++mode)
            {
                actual.fill(background);
                expected.fill(background);
                for (int y = 0; y < 4; ++y)
                    for (int x = 0; x < 5; ++x)
                    {
                        if (dx + x < 0 || dx + x >= 8 || dy + y < 0 || dy + y >= 6) continue;
                        auto pixel = source[y * 5 + x];
                        if (mode == 1 && pixel.a <= 10) continue;
                        expected[(dy + y) * 8 + dx + x] = mode == 2 ? old_lcd(pixel, background, pixel.a) : pixel;
                    }
                if (mode == 0) copy_buffer_by_id(nullptr, &sheet, source.data(), dx, dy, 5, 4);
                if (mode == 1) copy_buffer_by_id_without_alpha(nullptr, &sheet, source.data(), dx, dy, 5, 4);
                if (mode == 2) copy_buffer_blend_by_id(nullptr, &sheet, source.data(), dx, dy, 5, 4);
                assert(!std::memcmp(actual.data(), expected.data(), sizeof(actual)));
            }

    for (auto format : {PixelFormat::kRGBR, PixelFormat::kBGRR})
    {
        std::array<uint8_t, 10 * 6 * 4> output{}, reference{};
        output.fill(0xab);
        reference.fill(0xab);
        FrameBufferConfig fbc{output.data(), 10, 8, 6, format};
        rect(fbc, -2, 1, 5, 10, {12, 34, 56});
        for (int y = 1; y < 6; ++y)
            for (int x = 0; x < 5; ++x)
            {
                auto *pixel = reference.data() + (y * 10 + x) * 4;
                pixel[0]    = format == PixelFormat::kRGBR ? 12 : 56;
                pixel[1]    = 34;
                pixel[2]    = format == PixelFormat::kRGBR ? 56 : 12;
                pixel[3]    = 0;
            }
        assert(output == reference);
        rect(fbc, 7, 5, 1, 0, {12, 34, 56}); // GOP does not swap endpoints.
        assert(output == reference);
    }
    auto result    = LCD_AlphaBlend(foreground, background, 129);
    auto reference = old_lcd(foreground, background, 129);
    assert(!std::memcmp(&result, &reference, sizeof(result)));
    std::puts("legacy closed rectangles, copies, alpha threshold, LCD coverage and GOP layouts passed");
}
