#pragma once

#include <ttf.h>

// Native controls share the same logical pen and calibrated reference box.
// Keep bearings out of advances so selection, hit testing and text agree.
static inline int text_advance(const char *text, int size, bool mono = false)
{
    XTextMetrics metrics = {};
    return text_measure(text, size, mono, &metrics) ? metrics.advance_x : 0;
}

static inline XTextStyle text_ui_style(int size, bool mono = false)
{
    XTextStyle style = {};
    style.font = mono ? XTEXT_FONT_MONO : XTEXT_FONT_UI;
    style.size = size;
    style.anchor = XTEXT_ANCHOR_BASELINE;
    return style;
}

static inline int text_baseline_in_rect(const XTextMetrics &metrics, int y, int height)
{
    int reference_height = metrics.reference_bottom - metrics.reference_top;
    return y + (height - reference_height) / 2 - metrics.reference_top;
}

static inline bool text_draw_in_rect(SHEET *sheet, const char *text, SHEET_BUFFER color,
                                     int x, int y, int width, int height, int size,
                                     bool mono = false, bool center = false)
{
    XTextMetrics metrics = {};
    if (width <= 0 || height <= 0 || !text_measure(text, size, mono, &metrics)) return false;
    XTextRequest request = {};
    request.size = sizeof(request);
    request.version = XTEXT_VERSION;
    request.operation = XTEXT_DRAW;
    request.flags = XTEXT_CLIP;
    request.style = text_ui_style(size, mono);
    request.x = x + (center ? (width - metrics.advance_x) / 2 : 0);
    request.y = text_baseline_in_rect(metrics, y, height);
    request.clip_x = x;
    request.clip_y = y;
    request.clip_width = width;
    request.clip_height = height;
    request.color = ((uint32_t)color.a << 24) | ((uint32_t)color.r << 16) |
                    ((uint32_t)color.g << 8) | color.b;
    return ttf_text_draw(sheet, &request, text, NULL);
}
