#pragma once

// A deliberately non-legacy font fixture catches callers that still guess
// ascent=size, descent=4, or split a clipped run into independent glyphs.
struct TextDrawCall
{
    HDLE target;
    int x, y;
    XTextStyle style;
    XTextRect clip;
    bool clipped;
    std::string text;
};
static std::vector<TextDrawCall> text_draws;

extern "C" long long xapi_GetTextMetrics(const XTextStyle *style, const char *text, XTextMetrics *metrics)
{
    assert(style && metrics);
    *metrics = {};
    metrics->size = sizeof(*metrics);
    metrics->version = XTEXT_VERSION;
    metrics->ascent = static_cast<int>(style->size) - 3;
    metrics->descent = 5;
    metrics->line_height = metrics->ascent + metrics->descent;
    metrics->reference_top = 2 - metrics->ascent;
    metrics->reference_bottom = 0;
    metrics->x_height = style->size / 2;
    metrics->ch_width = 8;
    if (text)
    {
        ++text_measurements;
        for (const auto *p = reinterpret_cast<const unsigned char *>(text); *p; ++p)
            if ((*p & 0xc0) != 0x80) { metrics->advance_x += 8; ++metrics->glyphs; }
        if (std::strstr(text, "AV")) metrics->advance_x -= 2;
        metrics->ink_left = 1;
        metrics->ink_right = metrics->advance_x;
    }
    return 0;
}

struct TextPositionCall { std::string text; unsigned offset; };
static std::vector<TextPositionCall> text_positions;
extern "C" long long xapi_GetTextPosition(const XTextStyle *style, const char *text, unsigned offset, int *position)
{
    assert(style && text && position);
    ++text_measurements;
    text_positions.push_back({text, offset});
    int pen = 0;
    unsigned index = 0;
    unsigned char previous = 0;
    while (text[index])
    {
        const auto current = static_cast<unsigned char>(text[index]);
        if (previous == 'A' && current == 'V') pen -= 2;
        if (index == offset) { *position = pen; return 0; }
        const auto bytes = ime_utf8_scalar_bytes(text + index, std::strlen(text + index));
        if (!bytes || index + bytes > offset) return -22;
        pen += 8;
        previous = current;
        index += bytes;
    }
    if (index != offset) return -22;
    *position = pen;
    return 0;
}

extern "C" long long xapi_DrawTextEx(HDLE handle, int x, int y, const char *text, const XTextStyle *style,
                                     unsigned int, const XTextRect *clip)
{
    assert(text && style);
    text_draws.push_back({handle, x, y, *style, clip ? *clip : XTextRect{}, clip != nullptr, text});
    if (std::strstr(text, "marker")) ++marker_draws;
    return 0;
}

extern "C" void xapi_DrawTextTop(HDLE handle, int x, int y, WSTR text, unsigned int size, unsigned int color)
{
    const XTextStyle style {XTEXT_FONT_UI, size, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE,
                            XTEXT_REFERENCE_AUTO, 0};
    xapi_DrawTextEx(handle, x, y, text, &style, color, nullptr);
}

extern "C" void xapi_DrawMonoTextTop(HDLE handle, int x, int y, WSTR text, unsigned int color)
{
    const XTextStyle style {XTEXT_FONT_MONO, 10, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE,
                            XTEXT_REFERENCE_AUTO, 0};
    xapi_DrawTextEx(handle, x, y, text, &style, color, nullptr);
}
