#pragma once

#include <x3api.h>

// Application layout uses the same metrics as rasterization. In particular, a
// terminal row is a font line box, while a control label uses the reference box.
static inline XTextStyle xtext_style(UINT32 font, UINT32 size, UINT32 anchor)
{
    XTextStyle style = {font, size, XTEXT_SIZE_NATIVE, anchor, XTEXT_REFERENCE_AUTO, 0};
    return style;
}

static inline XTextMetrics xtext_metrics(UINT32 font, UINT32 size, const char *text = NULL)
{
    XTextStyle style = xtext_style(font, size, XTEXT_ANCHOR_REFERENCE);
    XTextMetrics metrics = {};
    if (xapi_GetTextMetrics(&style, text, &metrics) < 0)
    {
        metrics.ascent = size + size / 2;
        metrics.descent = size / 2;
        metrics.line_height = metrics.ascent + metrics.descent;
        metrics.reference_top = -metrics.ascent;
        metrics.reference_bottom = 0;
        metrics.ch_width = size;
    }
    return metrics;
}

static inline int xtext_reference_y(int top, int height, UINT32 font, UINT32 size)
{
    XTextMetrics metrics = xtext_metrics(font, size);
    return top + (height - (metrics.reference_bottom - metrics.reference_top)) / 2;
}

static inline int xtext_reference_position(UINT32 font, UINT32 size, const char *text, UINT32 byte_offset)
{
    XTextStyle style = xtext_style(font, size, XTEXT_ANCHOR_REFERENCE);
    XTextMetrics metrics = xtext_metrics(font, size, text);
    INT32 position = metrics.advance_x;
    xapi_GetTextPosition(&style, text, byte_offset, &position);
    // Reference-top drawing places the first visible pixel at the supplied x.
    // Translate the logical pen returned by the caret API to that same origin.
    return position - metrics.ink_left;
}

static inline void xtext_draw_ui_row(HDLE handle, int x, int top, int height, char *text, UINT32 size, UINT32 color)
{
    xapi_DrawTextTop(handle, x, xtext_reference_y(top, height, XTEXT_FONT_UI, size), text, size, color);
}

enum XTextHorizontalAlignment
{
    XTEXT_ALIGN_LEFT,
    XTEXT_ALIGN_CENTER,
    XTEXT_ALIGN_RIGHT,
};

// Rectangles belong to the application's layout. Font fitting changes only the
// requested size; it never stretches glyphs or relies on an old raster offset.
static inline UINT32 xtext_draw_ui_rect(HDLE handle, int x, int top, int width, int height,
                                       const char *text, UINT32 size, UINT32 color,
                                       XTextHorizontalAlignment alignment = XTEXT_ALIGN_LEFT,
                                       UINT32 minimum_size = 0)
{
    if (text == NULL || size == 0 || width <= 0 || height <= 0) return 0;
    if (minimum_size == 0 || minimum_size > size) minimum_size = size;
    int rows = 1;
    for (const char *p = text; *p; ++p) if (*p == '\n') ++rows;
    XTextMetrics metrics;
    int ink_width, reference_height;
    while (true)
    {
        metrics = xtext_metrics(XTEXT_FONT_UI, size, text);
        ink_width = metrics.ink_right - metrics.ink_left;
        reference_height = metrics.reference_bottom - metrics.reference_top + (rows - 1) * metrics.line_height;
        int offset_y = (height - reference_height) / 2;
        bool fits = ink_width <= width && reference_height <= height && offset_y + metrics.ink_top >= 0 &&
                    offset_y + metrics.ink_bottom <= height;
        if (fits || size == minimum_size) break;
        --size;
    }
    const int clip_x = x;
    if (alignment == XTEXT_ALIGN_CENTER) x += (width - ink_width) / 2;
    else if (alignment == XTEXT_ALIGN_RIGHT) x += width - ink_width;
    int text_y = top + (height - reference_height) / 2;
    XTextStyle style = xtext_style(XTEXT_FONT_UI, size, XTEXT_ANCHOR_REFERENCE);
    // Keep the clip at the original layout position for centered/right labels.
    XTextRect clip = {clip_x, top, width, height};
    xapi_DrawTextEx(handle, x, text_y, text, &style, color, &clip);
    return size;
}

static inline bool xtext_wrap_ui(const char *text, UINT32 size, int width, char *out, unsigned capacity)
{
    unsigned used = 0, line_start = 0, last_space = 0;
    while (*text && used + 5 < capacity)
    {
        unsigned char ch = (unsigned char)*text;
        unsigned count = ch < 0x80 ? 1 : ch < 0xe0 ? 2 : ch < 0xf0 ? 3 : 4;
        unsigned start = used;
        for (unsigned i = 0; i < count && *text; ++i) out[used++] = *text++;
        out[used] = 0;
        if (ch == '\n') { line_start = used; last_space = 0; continue; }
        if (ch == ' ') last_space = start;
        XTextMetrics metrics = xtext_metrics(XTEXT_FONT_UI, size, out + line_start);
        if (metrics.advance_x <= width || start == line_start) continue;
        if (last_space > line_start)
        {
            out[last_space] = '\n';
            line_start = last_space + 1;
        }
        else
        {
            memmove(out + start + 1, out + start, used - start + 1);
            out[start] = '\n';
            ++used;
            line_start = start + 1;
        }
        last_space = 0;
    }
    out[used] = 0;
    return *text == 0;
}

static inline UINT32 xtext_draw_ui_wrapped_rect(HDLE handle, int x, int top, int width, int height,
                                               const char *text, UINT32 size, UINT32 color,
                                               UINT32 minimum_size = 0)
{
    if (text == NULL || size == 0 || width <= 0 || height <= 0) return 0;
    if (minimum_size == 0 || minimum_size > size) minimum_size = size;
    char wrapped[1024];
    while (true)
    {
        xtext_wrap_ui(text, size, width, wrapped, sizeof(wrapped));
        XTextMetrics metrics = xtext_metrics(XTEXT_FONT_UI, size, wrapped);
        int rows = 1;
        for (const char *p = wrapped; *p; ++p) if (*p == '\n') ++rows;
        int reference_height = metrics.reference_bottom - metrics.reference_top + (rows - 1) * metrics.line_height;
        int offset = (height - reference_height) / 2;
        if ((reference_height <= height && offset + metrics.ink_top >= 0 && offset + metrics.ink_bottom <= height) ||
            size == minimum_size) break;
        --size;
    }
    return xtext_draw_ui_rect(handle, x, top, width, height, wrapped, size, color);
}

static inline void xtext_draw_mono_row(HDLE handle, int x, int top, int height, char *text, UINT32 color)
{
    xapi_DrawMonoTextTop(handle, x, xtext_reference_y(top, height, XTEXT_FONT_MONO, 10), text, color);
}

// Button labels retain the mono face while centering their visible horizontal
// bounds and calibrated reference height in the actual clickable rectangle.
static inline void xtext_draw_mono_rect(HDLE handle, int x, int top, int width, int height,
                                       const char *text, UINT32 color)
{
    if (width <= 0 || height <= 0 || text == NULL) return;
    XTextStyle style = xtext_style(XTEXT_FONT_MONO, 10, XTEXT_ANCHOR_REFERENCE);
    XTextMetrics metrics = xtext_metrics(XTEXT_FONT_MONO, 10, text);
    int ink_width = metrics.ink_right - metrics.ink_left;
    XTextRect clip = {x, top, width, height};
    xapi_DrawTextEx(handle, x + (width - ink_width) / 2,
                    top + (height - (metrics.reference_bottom - metrics.reference_top)) / 2,
                    text, &style, color, &clip);
}

struct XTextMonoCell
{
    int width;
    int height;
    int baseline;
};

static inline const XTextMonoCell &xtext_mono_cell()
{
    static XTextMonoCell cell = {};
    if (cell.height == 0)
    {
        XTextMetrics metrics = xtext_metrics(XTEXT_FONT_MONO, 10);
        cell.width = metrics.ch_width > 0 ? metrics.ch_width : 9;
        cell.height = metrics.line_height;
        if (cell.height < metrics.ascent + metrics.descent) cell.height = metrics.ascent + metrics.descent;
        if (cell.height < 1) cell.height = 20;
        cell.baseline = metrics.ascent + (cell.height - metrics.ascent - metrics.descent) / 2;
    }
    return cell;
}

static inline void xtext_draw_mono_line(HDLE handle, int x, int top, const char *text, UINT32 color)
{
    XTextStyle style = xtext_style(XTEXT_FONT_MONO, 10, XTEXT_ANCHOR_BASELINE);
    xapi_DrawTextEx(handle, x, top + xtext_mono_cell().baseline, text, &style, color, NULL);
}
