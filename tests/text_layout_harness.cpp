// Exercise the production font layout with real trusted font files.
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
#include <graphics/accel2d.h>
#include <ttf.h>

stbtt_fontinfo font = {}, font_c = {};
static stbtt_fontinfo font_light = {}, font_bold = {};

int ttf_font_acquire(uint32_t role, TTFFontFace *face)
{
    if (role > XTEXT_FONT_BOLD) return -22;
    stbtt_fontinfo *faces[] = {&font, &font_c, &font_light, &font_bold};
    *face = {faces[role], 1, role, nullptr};
    return 0;
}

void ttf_font_release(TTFFontFace *) {}
SHEET_BUFFER LCD_AlphaBlend(SHEET_BUFFER fg, SHEET_BUFFER bg, uint8_t coverage)
{
    const auto result = g2d_blend_coverage({fg.r, fg.g, fg.b, fg.a}, {bg.r, bg.g, bg.b, bg.a}, coverage);
    return {result.r, result.g, result.b, result.a};
}
int chartorune(Rune *out, const char *text)
{
    unsigned char c = *text;
    if (c < 128) { *out = c; return 1; }
    int length = c < 224 ? 2 : c < 240 ? 3 : 4;
    unsigned value = c & (127 >> length);
    for (int n = 1; n < length; ++n) {
        if (!text[n] || (text[n] & 192) != 128) { *out = 0xfffd; return 1; }
        value = (value << 6) | (text[n] & 63);
    }
    *out = value;
    return length;
}
#include "../font/ttf/text_layout.cpp"

struct Canvas
{
    std::vector<SHEET_BUFFER> pixels;
    SHEET sheet;
    Canvas() : pixels(1024 * 512), sheet{pixels.data(), 1024, 512} {}
};

static unsigned recorded_overlays;
static unsigned recorded_layers;
static bool reject_overlay;

static bool composite_overlay(SHEET *sheet, int x, int y, int width, int height,
                              SHEET_BUFFER *const *layers, unsigned count, void *)
{
    ++recorded_overlays;
    recorded_layers = count;
    assert(x >= 0 && width > 0 && x + width <= int(sheet->width));
    assert(y >= 0 && height > 0 && y + height <= int(sheet->height));
    if (reject_overlay) return false;
    G2DSurfaceView destination{};
    assert(g2d_view_init_packed(&destination, sheet->buffer, sheet->width, sheet->height,
                               G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    const G2DRect area{0, 0, uint32_t(width), uint32_t(height)};
    assert(count && count <= ttf_text_composite_layers);
    for (unsigned i = 0; i < count; ++i)
    {
        G2DSurfaceView source{};
        assert(g2d_view_init_packed(&source, layers[i], width, height, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
        assert(g2d_composite(&destination, x, y, &source, &area, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    }
    return true;
}

static void verify_text_compositing()
{
    Canvas background, direct, deferred;
    for (size_t i = 0; i < background.pixels.size(); ++i)
    {
        background.pixels[i] = {uint8_t(i * 37), uint8_t(i / 33), uint8_t(i * 9 + 1), uint8_t(i / 13)};
    }
    const size_t bytes = background.pixels.size() * sizeof(SHEET_BUFFER);
    auto reset = [&] {
        std::memcpy(direct.sheet.buffer, background.sheet.buffer, bytes);
        std::memcpy(deferred.sheet.buffer, background.sheet.buffer, bytes);
        recorded_overlays = 0;
        recorded_layers = 0;
    };
    XTextRequest request{};
    request.style = {XTEXT_FONT_UI, 23, XTEXT_SIZE_EM_PIXELS, XTEXT_ANCHOR_BASELINE, XTEXT_REFERENCE_AUTO, 0};
    request.clip_x = 2;
    request.clip_y = 3;
    request.clip_width = 37;
    request.clip_height = 26;

    for (bool clipped : {false, true})
    {
        request.x = clipped ? -3 : 28;
        request.y = clipped ? 13 : 52;
        request.flags = XTEXT_INK_LEFT | (clipped ? XTEXT_CLIP : 0U);
        for (uint32_t color : {0x00ef932aU, 0x01ef932aU, 0x7bef932aU, 0xffef932aU})
        {
            reset();
            request.color = color;
            XTextMetrics expected{}, actual{};
            assert(ttf_text_draw(&direct.sheet, &request, "H\tA\nM", &expected));
            assert(ttf_text_draw(&deferred.sheet, &request, "H\tA\nM", &actual, nullptr, composite_overlay));
            assert(!std::memcmp(&expected, &actual, sizeof(expected)));
            assert(!std::memcmp(direct.sheet.buffer, deferred.sheet.buffer, bytes));
            assert(recorded_overlays == ((color >> 24) ? 1U : 0U));
            if (color >> 24) assert(std::memcmp(background.sheet.buffer, deferred.sheet.buffer, bytes));
        }
    }
    request.color = 0x7bef932aU;
    request.flags = 0;
    request.x = request.y = 50;
    reset();
    // Carriage return overlays the same glyph at the same position. Drawing
    // twice must round against the real destination twice.
    assert(!ttf_text_draw(&deferred.sheet, &request, "H\rH", nullptr, nullptr, composite_overlay));
    assert(recorded_overlays == 0 && !std::memcmp(background.sheet.buffer, deferred.sheet.buffer, bytes));
    assert(ttf_text_draw(&direct.sheet, &request, "H\rH", nullptr));
    assert(ttf_text_draw(&deferred.sheet, &request, "H", nullptr, nullptr, composite_overlay));
    assert(std::memcmp(direct.sheet.buffer, deferred.sheet.buffer, bytes));

    for (const char *run : {"H\rH", "H\rA\rH\rH"})
    {
        reset();
        XTextMetrics expected{}, actual{};
        assert(ttf_text_draw(&direct.sheet, &request, run, &expected));
        assert(ttf_text_draw(&deferred.sheet, &request, run, &actual, nullptr, composite_overlay, nullptr, 4));
        assert(recorded_overlays == 1 && recorded_layers == (std::strlen(run) == 3 ? 2U : 4U));
        assert(!std::memcmp(&expected, &actual, sizeof(expected)));
        assert(!std::memcmp(direct.sheet.buffer, deferred.sheet.buffer, bytes));
    }
    reset();
    assert(!ttf_text_draw(&deferred.sheet, &request, "H\rH\rH\rH\rH", nullptr, nullptr,
                          composite_overlay, nullptr, 4));
    assert(!recorded_overlays && !std::memcmp(background.sheet.buffer, deferred.sheet.buffer, bytes));

    reset();
    reject_overlay = true;
    assert(!ttf_text_draw(&deferred.sheet, &request, "H", nullptr, nullptr, composite_overlay));
    reject_overlay = false;
    assert(recorded_overlays == 1 && !std::memcmp(background.sheet.buffer, deferred.sheet.buffer, bytes));
}

static XTextMetrics measure(const XTextStyle &style, const char *text)
{
    XTextMetrics metrics = {};
    assert(ttf_text_metrics(&style, text, &metrics));
    assert(metrics.size == sizeof(metrics) && metrics.version == XTEXT_VERSION);
    return metrics;
}

static XTextMetrics draw(Canvas &canvas, XTextStyle style, const char *text, int x, int y,
                          unsigned flags = 0, int cx = 0, int cy = 0, int cw = 0, int ch = 0)
{
    XTextRequest request = {};
    request.style = style; request.x = x; request.y = y; request.color = 0xffffffff;
    request.flags = flags; request.clip_x = cx; request.clip_y = cy;
    request.clip_width = cw; request.clip_height = ch;
    XTextMetrics metrics;
    assert(ttf_text_draw(&canvas.sheet, &request, text, &metrics));
    return metrics;
}

int main(int argc, char **argv)
{
    assert(argc > 1);
    std::vector<std::vector<unsigned char>> files;
    for (int n = 1; n < argc; ++n) {
        std::ifstream input(argv[n], std::ios::binary);
        assert(input.good());
        files.emplace_back(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
    unsigned cases = 0;
    for (const auto &data : files) {
        assert(stbtt_InitFont(&font, data.data(), stbtt_GetFontOffsetForIndex(data.data(), 0)));
        font_c = font;
        font_light = font_bold = font;
        verify_text_compositing();
        for (unsigned unit : {XTEXT_SIZE_NATIVE, XTEXT_SIZE_EM_PIXELS}) {
            for (unsigned role : {XTEXT_FONT_UI, XTEXT_FONT_MONO, XTEXT_FONT_LIGHT, XTEXT_FONT_BOLD}) {
                for (unsigned size : {8U, 9U, 10U, 11U, 12U, 14U, 16U, 20U, 24U, 32U, 36U, 40U}) {
                    XTextStyle style = {role, size, unit, XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
                    auto metrics = measure(style, "AV To 中文 Agj É");
                    assert(metrics.line_height >= metrics.ascent + metrics.descent);
                    assert(metrics.reference_top < metrics.reference_bottom);
                    Canvas reference;
                    auto dirty = draw(reference, style, "H田", 100, 100);
                    if (role != XTEXT_FONT_MONO && stbtt_FindGlyphIndex(&font, 0x7530)) {
                        assert(dirty.ink_top == 0); // actual H+田 calibration, not font ascender
                    }
                    Canvas baseline;
                    XTextStyle base = style; base.anchor = XTEXT_ANCHOR_BASELINE;
                    draw(baseline, base, "H田", 100, 100 - metrics.reference_top);
                    assert(std::memcmp(reference.pixels.data(), baseline.pixels.data(),
                                       reference.pixels.size() * sizeof(SHEET_BUFFER)) == 0);
                    Canvas line_top;
                    XTextStyle line = style; line.anchor = XTEXT_ANCHOR_LINE_TOP;
                    draw(line_top, line, "H田", 100, 100 - metrics.reference_top - metrics.ascent);
                    assert(std::memcmp(reference.pixels.data(), line_top.pixels.data(),
                                       reference.pixels.size() * sizeof(SHEET_BUFFER)) == 0);
                    Canvas full, clipped;
                    draw(full, base, "AV 中文 Agj ÉAV", -7, 100);
                    auto visible = draw(clipped, base, "AV 中文 Agj ÉAV", -7, 100, XTEXT_CLIP, 13, 71, 91, 43);
                    for (int y = 0; y < 512; ++y) for (int x = 0; x < 1024; ++x) {
                        bool inside = x >= 13 && x < 104 && y >= 71 && y < 114;
                        assert(clipped.pixels[y * 1024 + x].a == (inside ? full.pixels[y * 1024 + x].a : 0));
                    }
                    assert(!visible.ink_right || visible.ink_left - 7 >= 13);
                    Canvas aligned;
                    auto aligned_bounds = draw(aligned, style, "jAg", 100, 100, XTEXT_INK_LEFT);
                    assert(aligned_bounds.ink_left >= 0);
                    auto single = measure(style, "Hg");
                    auto lines = measure(style, "Hg\nHg");
                    assert(lines.ink_bottom == single.ink_bottom + metrics.line_height);
                    assert(lines.advance_x == single.advance_x);
                    assert(measure(style, "").advance_x == 0);
                    assert(measure(style, "AV ").advance_x > measure(style, "AV").advance_x);
                    XTextMetrics caret;
                    assert(ttf_text_position(&style, "AV中文", 1, &caret));
                    int a = stbtt_FindGlyphIndex(&font, 'A'), v = stbtt_FindGlyphIndex(&font, 'V');
                    int aw, ab;
                    stbtt_GetGlyphHMetrics(&font, a, &aw, &ab);
                    assert(caret.advance_x == pixel_round((aw + stbtt_GetGlyphKernAdvance(&font, a, v)) * font_scale(style, &font)));
                    assert(!ttf_text_position(&style, "中文", 1, &caret));
                    assert(ttf_text_position(&style, "AV中文", 8, &caret));
                    assert(caret.advance_x == measure(style, "AV中文").advance_x);
                    std::string long_text;
                    for (int i = 0; i < 180; ++i) long_text += "AV中文";
                    auto long_metrics = measure(style, long_text.c_str());
                    float pen = 0, scale = font_scale(style, &font);
                    int previous = 0;
                    const char *cursor = long_text.c_str();
                    while (*cursor) {
                        Rune rune; cursor += chartorune(&rune, cursor);
                        int glyph = stbtt_FindGlyphIndex(&font, rune), advance, bearing;
                        if (previous) pen += stbtt_GetGlyphKernAdvance(&font, previous, glyph) * scale;
                        stbtt_GetGlyphHMetrics(&font, glyph, &advance, &bearing);
                        pen += advance * scale; previous = glyph;
                    }
                    assert(long_metrics.advance_x == pixel_round(pen));
                    ++cases;
                }
            }
        }
    }
    assert(files.size() >= 2);
    assert(stbtt_InitFont(&font, files[0].data(), stbtt_GetFontOffsetForIndex(files[0].data(), 0)));
    assert(stbtt_InitFont(&font_c, files[1].data(), stbtt_GetFontOffsetForIndex(files[1].data(), 0)));
    XTextStyle mono = {XTEXT_FONT_MONO, 12, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_BASELINE, XTEXT_REFERENCE_AUTO, 0};
    XTextStyle ui = mono; ui.font = XTEXT_FONT_UI;
    for (const char *sample : {"é", "ß", "ç", "體", "灣", "ひ", "カ"})
    {
        Rune rune; int bytes = chartorune(&rune, sample);
        assert(!stbtt_FindGlyphIndex(&font_c, rune) && stbtt_FindGlyphIndex(&font, rune));
        auto metrics = measure(mono, sample);
        assert(metrics.advance_x == metrics.ch_width * (rune >= 0x2e80 ? 2 : 1));
        Canvas fallback, reference;
        draw(fallback, mono, sample, 100, 100);
        draw(reference, ui, sample, 100, 100);
        assert(!std::memcmp(fallback.pixels.data(), reference.pixels.data(),
                            fallback.pixels.size() * sizeof(SHEET_BUFFER)));
        std::string pair = std::string(sample) + "A";
        XTextMetrics caret;
        assert(ttf_text_position(&mono, pair.c_str(), bytes, &caret));
        assert(caret.advance_x == metrics.advance_x);
        assert(ttf_text_position(&mono, pair.c_str(), pair.size(), &caret));
        assert(caret.advance_x == measure(mono, pair.c_str()).advance_x);
    }
    XTextStyle bad = {0, 0, 0, 0, 0, 0}; XTextMetrics result;
    assert(!ttf_text_metrics(&bad, "bad", &result));
    std::printf("TEXT_LAYOUT PASS %u real-font configurations; anchors, RGBA composite, clip, advances, long UTF8\n",
                cases);
}
