// Exercise production caption rendering with real glyph coverage and RGB blending.
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>
#define STB_TRUETYPE_IMPLEMENTATION
#include "../font/ttf/stb_ttf.h"
#undef STB_TRUETYPE_IMPLEMENTATION
#include <ttf.h>
#include <graphics/text_layout.h>

using CHAR8 = char;
using G2DColor = SHEET_BUFFER;
struct SHEET_INFO {};
static stbtt_fontinfo font = {}, font_c = {};

int ttf_font_acquire(uint32_t role, TTFFontFace *face)
{
    *face = {role == XTEXT_FONT_MONO ? &font_c : &font, 1, role, nullptr};
    return 0;
}

void ttf_font_release(TTFFontFace *) {}

#include <coverage_blend.inc>

SHEET_BUFFER LCD_AlphaBlend(SHEET_BUFFER foreground, SHEET_BUFFER background, uint8_t coverage)
{
    return g2d_blend_coverage(foreground, background, coverage);
}

int chartorune(Rune *out, const char *text)
{
    unsigned char c = *text;
    if (c < 128) { *out = c; return 1; }
    int length = c < 224 ? 2 : c < 240 ? 3 : 4;
    unsigned value = c & (127 >> length);
    for (int n = 1; n < length; ++n)
    {
        if (!text[n] || (text[n] & 192) != 128) { *out = 0xfffd; return 1; }
        value = (value << 6) | (text[n] & 63);
    }
    *out = value;
    return length;
}

#include "../font/ttf/text_layout.cpp"

static int fail_after = -1;
static unsigned live_allocations;

static void *caption_allocate(size_t bytes)
{
    if (fail_after == 0) return nullptr;
    if (fail_after > 0) --fail_after;
    void *result = std::malloc(bytes);
    if (result) ++live_allocations;
    return result;
}

static void caption_free(void *pointer)
{
    if (pointer) { assert(live_allocations); --live_allocations; }
    std::free(pointer);
}

static uint32_t min_u32(uint32_t a, uint32_t b) { return std::min(a, b); }

#define malloc caption_allocate
#define free caption_free
#include <window_caption.inc>
#undef malloc
#undef free

struct Canvas
{
    std::vector<SHEET_BUFFER> pixels;
    SHEET sheet;
    Canvas(unsigned width, unsigned height, SHEET_BUFFER color)
        : pixels(size_t(width) * height, color), sheet{pixels.data(), width, height} {}
};

static void draw_coverage(Canvas &canvas, const char *title, unsigned frame_width)
{
    XTextMetrics metrics = {};
    assert(text_measure(title, CAPTION_FONT_SIZE, false, &metrics));
    XTextRequest request = {};
    request.style = text_ui_style(CAPTION_FONT_SIZE);
    request.flags = XTEXT_CLIP | XTEXT_INK_LEFT;
    request.x = CAPTION_TEXT_LEFT;
    request.y = text_baseline_in_rect(metrics, CAPTION_CONTENT_TOP, CAPTION_CONTENT_HEIGHT);
    request.clip_x = CAPTION_TEXT_LEFT;
    request.clip_y = CAPTION_CONTENT_TOP;
    request.clip_width = int(frame_width) - 90;
    request.clip_height = CAPTION_CONTENT_HEIGHT;
    request.color = 0xff000000;
    assert(ttf_text_draw(&canvas.sheet, &request, title, nullptr));
}

static void test_blend_range()
{
    // White must stay white at every alpha, including the former 257 -> 1 case.
    for (unsigned alpha = 0; alpha < 256; ++alpha)
    {
        for (unsigned coverage = 0; coverage < 256; ++coverage)
        {
            SHEET_BUFFER white{255, 255, 255, (uint8_t)alpha};
            auto result = blend_caption_coverage(white, 255, coverage);
            assert(result.r == 255 && result.g == 255 && result.b == 255);
            assert(result.a >= alpha && result.a >= coverage);
            SHEET_BUFFER background{207, 243, 254, (uint8_t)alpha};
            for (uint8_t foreground : {uint8_t(0), uint8_t(255)})
            {
                result = blend_caption_coverage(background, foreground, coverage);
                double a = coverage / 255.0, b = alpha / 255.0;
                double output = a + b * (1 - a);
                if (!coverage) continue;
                const unsigned original[] = {background.r, background.g, background.b};
                const unsigned channels[] = {result.r, result.g, result.b};
                for (unsigned i = 0; i < 3; ++i)
                {
                    double expected = (foreground * a + original[i] * b * (1 - a)) / output;
                    assert(std::abs(double(channels[i]) - expected) <= .501);
                }
                assert(std::abs(double(result.a) - output * 255) <= .501);
            }
        }
    }
}

static void test_pixels()
{
    unsigned cases = 0, halo_pixels = 0;
    const char *titles[] = {"About Windows", u8"文件管理器 — 中文窗口", "jAgjp AV To É",
                           "A very long title with spaces and trailing text 0123456789", "", "   "};
    for (unsigned frame_width : {93U, 180U, 312U, 572U})
    {
        for (unsigned height : {8U, 27U, 40U})
        {
            for (unsigned alpha : {0U, 1U, 3U, 48U, 128U, 200U, 254U, 255U})
            {
                for (const char *title : titles)
                {
                    SHEET_BUFFER background{207, 243, 254, (uint8_t)alpha};
                    Canvas canvas(frame_width + 24, height, background);
                    Canvas coverage(frame_width + 24, height, {0, 0, 0, 0});
                    draw_coverage(coverage, title, frame_width);
                    draw_window_title(nullptr, &canvas.sheet, const_cast<char *>(title), frame_width);
                    assert(!live_allocations);
                    for (unsigned y = 0; y < height; ++y)
                    {
                        for (unsigned x = 0; x < frame_width + 24; ++x)
                        {
                            size_t index = size_t(y) * canvas.sheet.width + x;
                            auto pixel = canvas.pixels[index];
                            bool inside = x >= CAPTION_TEXT_LEFT - CAPTION_GLOW_RADIUS &&
                                          x < CAPTION_TEXT_LEFT + frame_width - 90 &&
                                          y >= CAPTION_CONTENT_TOP &&
                                          y < CAPTION_CONTENT_TOP + CAPTION_CONTENT_HEIGHT;
                            if (!inside || !*title || !std::strcmp(title, "   "))
                                assert(!std::memcmp(&pixel, &background, sizeof(pixel)));
                            if (!coverage.pixels[index].a)
                            {
                                // A halo can only brighten a pixel outside the glyph.
                                // Dark outliers here are the reported scattered dots.
                                assert(pixel.r >= background.r && pixel.g >= background.g && pixel.b >= background.b);
                                assert(pixel.a >= background.a);
                                halo_pixels += pixel.r > background.r;
                            }
                            else if (coverage.pixels[index].a == 255)
                                assert(pixel.r == 0 && pixel.g == 0 && pixel.b == 0 && pixel.a == 255);
                        }
                    }
                    ++cases;
                }
            }
        }
    }
    assert(halo_pixels);
    for (int failure : {0, 1})
    {
        Canvas actual(336, 40, {230, 245, 255, 128}), expected(336, 40, {230, 245, 255, 128});
        draw_coverage(expected, "Allocation failure", 312);
        fail_after = failure;
        draw_window_title(nullptr, &actual.sheet, (char *)"Allocation failure", 312);
        fail_after = -1;
        assert(!live_allocations);
        assert(!std::memcmp(actual.pixels.data(), expected.pixels.data(),
                            actual.pixels.size() * sizeof(SHEET_BUFFER)));
    }
    std::printf("CAPTION PASS %u real-font cases; no dark pixels outside glyphs, clipping, alpha, OOM fallback\n", cases);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    std::vector<std::vector<unsigned char>> files;
    for (int n = 1; n < argc; ++n)
    {
        std::ifstream input(argv[n], std::ios::binary);
        assert(input.good());
        files.emplace_back(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
    assert(stbtt_InitFont(&font, files[0].data(), 0));
    assert(stbtt_InitFont(&font_c, files[1].data(), 0));
    test_blend_range();
    test_pixels();
}
