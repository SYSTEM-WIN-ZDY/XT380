#pragma once

#include <cassert>
#include <cstring>
#include <x3api.h>

// Hosted state-machine tests keep their existing observable draw boundary and
// width model. Real font rasterization and pixel clipping are covered in QEMU.
INT64 xapi_GetTextMetrics(const XTextStyle *style, const char *text, XTextMetrics *metrics)
{
    assert(style && metrics && style->font <= XTEXT_FONT_MONO && style->size > 0 &&
           style->unit == XTEXT_SIZE_NATIVE && !style->reserved);
    *metrics = {};
    metrics->size = sizeof(*metrics);
    metrics->version = XTEXT_VERSION;
    metrics->ascent = style->size * 3 / 2;
    metrics->descent = style->size / 2;
    metrics->line_height = metrics->ascent + metrics->descent;
    metrics->reference_top = -(INT32)(style->size * 13 / 10);
    metrics->ch_width = xapi_CalcTextWidth((char *)"0", style->size);
    metrics->advance_x = text ? xapi_CalcTextWidth(const_cast<char *>(text), style->size) : 0;
    metrics->ink_right = metrics->advance_x;
    metrics->ink_bottom = text && *text ? -metrics->reference_top : 0;
    return 0;
}

INT64 xapi_DrawTextEx(HDLE handle, INT32 x, INT32 y, const char *text, const XTextStyle *style,
                      UINT32 color, const XTextRect *clip)
{
    assert(style && text && x >= 0 && y >= 0);
    if (clip) assert(clip->width > 0 && clip->height > 0);
    xapi_DrawText(handle, x, y, const_cast<char *>(text), style->size, color);
    return 0;
}

void xapi_DrawTextTop(HDLE handle, INT32 x, INT32 y, char *text, UINT32 size, UINT32 color)
{
    XTextStyle style = {XTEXT_FONT_UI, size, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
    xapi_DrawTextEx(handle, x, y, text, &style, color, NULL);
}

void xapi_DrawMonoTextTop(HDLE handle, INT32 x, INT32 y, char *text, UINT32 color)
{
    XTextStyle style = {XTEXT_FONT_MONO, 10, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
    xapi_DrawTextEx(handle, x, y, text, &style, color, NULL);
}

void xapi_DrawTextInRect(HDLE handle, INT32 x, INT32 y, INT32 width, INT32 height,
                        char *text, UINT32 size, UINT32 color)
{
    if (width <= 0 || height <= 0) return;
    XTextStyle style = {XTEXT_FONT_UI, size, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
    XTextMetrics metrics = {};
    xapi_GetTextMetrics(&style, text, &metrics);
    XTextRect clip = {x, y, width, height};
    xapi_DrawTextEx(handle, x + (width - metrics.ink_right + metrics.ink_left) / 2,
                    y + (height - metrics.reference_bottom + metrics.reference_top) / 2,
                    text, &style, color, &clip);
}
