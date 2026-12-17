#include "./include/libsys.h"
#include "./include/xguiapi.h"

namespace {
INT64 submit_text(XTextRequest *request, const XTTF *font)
{
    request->size    = sizeof(*request);
    request->version = XTEXT_VERSION;
    if (font == NULL) return (INT64)enter_syscall(XAPI_TEXT_LAYOUT, (UINT64)request, 0, 0, 0, 0, 0);
    if (font->size != sizeof(*font) || font->version != XTTF_VERSION || !font->handle || font->reserved) return -9;
    XTextRequestV2 extended  = {};
    extended.base            = *request;
    extended.base.size       = sizeof(extended);
    extended.base.version    = XTEXT_VERSION_SPECIFY;
    extended.base.style.font = XTEXT_FONT_SPECIFY;
    extended.font_handle     = font->handle;
    return (INT64)enter_syscall(XAPI_TEXT_LAYOUT, (UINT64)&extended, 0, 0, 0, 0, 0);
}

INT64 draw_text(HDLE handle, INT32 x, INT32 y, const char *text, const XTextStyle *style, UINT32 color,
                const XTextRect *clip, const XTTF *font, XTextMetrics *metrics = NULL, bool ink_left = false)
{
    if (style == NULL || text == NULL) return -22;
    XTextRequest request = {};
    request.operation    = XTEXT_DRAW;
    request.handle       = handle;
    request.text         = (UINT64)text;
    request.result       = (UINT64)metrics;
    request.style        = *style;
    request.x            = x;
    request.y            = y;
    request.color        = (color >> 8) | (color << 24);
    if (ink_left || style->anchor == XTEXT_ANCHOR_REFERENCE) request.flags |= XTEXT_INK_LEFT;
    if (clip != NULL)
    {
        request.flags       |= XTEXT_CLIP;
        request.clip_x       = clip->x;
        request.clip_y       = clip->y;
        request.clip_width   = clip->width;
        request.clip_height  = clip->height;
    }
    return submit_text(&request, font);
}

XTextStyle legacy_style(UINT32 role, UINT32 size)
{
    const XTextStyle style = {role, size, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_LINE_TOP, XTEXT_REFERENCE_AUTO, 0};
    return style;
}

INT64 draw_native(HDLE handle, INT32 x, INT32 y, const char *text, UINT32 size, UINT32 color, UINT32 role,
                  const XTTF *font, UINT32 *width)
{
    const XTextStyle style   = legacy_style(role, size);
    XTextMetrics     metrics = {};
    INT64            result  = draw_text(handle, x, y, text, &style, color, NULL, font, width ? &metrics : NULL, true);
    if (result == 0 && width) *width = metrics.advance_x > 0 ? (UINT32)metrics.advance_x : 0;
    return result;
}

INT64 measure_width(const char *text, UINT32 size, UINT32 role, const XTTF *font)
{
    if (text == NULL) return -22;
    const XTextStyle style   = legacy_style(role, size);
    XTextMetrics     metrics = {};
    INT64            result =
        font ? xapi_GetTextMetricsSpecify(font, &style, text, &metrics) : xapi_GetTextMetrics(&style, text, &metrics);
    return result < 0 ? result : metrics.advance_x;
}
} // namespace

extern "C" INT64 xapi_GetTextMetrics(const XTextStyle *style, const char *text, XTextMetrics *metrics)
{
    if (style == NULL || metrics == NULL) return -22;
    XTextRequest request = {};
    request.size         = sizeof(request);
    request.version      = XTEXT_VERSION;
    request.operation    = text ? XTEXT_MEASURE : XTEXT_GET_FONT;
    request.text         = (UINT64)text;
    request.result       = (UINT64)metrics;
    request.style        = *style;
    return (INT64)enter_syscall(XAPI_TEXT_LAYOUT, (UINT64)&request, 0, 0, 0, 0, 0);
}

extern "C" INT64 xapi_GetTextPosition(const XTextStyle *style, const char *text, UINT32 byte_offset, INT32 *position_x)
{
    if (style == NULL || text == NULL || position_x == NULL) return -22;
    XTextMetrics metrics = {};
    XTextRequest request = {};
    request.size         = sizeof(request);
    request.version      = XTEXT_VERSION;
    request.operation    = XTEXT_CARET;
    request.text         = (UINT64)text;
    request.result       = (UINT64)&metrics;
    request.style        = *style;
    request.byte_offset  = byte_offset;
    INT64 result         = (INT64)enter_syscall(XAPI_TEXT_LAYOUT, (UINT64)&request, 0, 0, 0, 0, 0);
    if (result == 0) *position_x = metrics.advance_x;
    return result;
}

extern "C" INT64 xapi_DrawTextEx(HDLE handle, INT32 x, INT32 y, const char *text, const XTextStyle *style, UINT32 color,
                                 const XTextRect *clip)
{
    return draw_text(handle, x, y, text, style, color, clip, NULL);
}

extern "C" INT64 xapi_DrawTextLight(HDLE handle, INT32 x, INT32 y, const char *text, UINT32 size, UINT32 color)
{
    return draw_native(handle, x, y, text, size, color, XTEXT_FONT_LIGHT, NULL, NULL);
}

extern "C" INT64 xapi_DrawTextBold(HDLE handle, INT32 x, INT32 y, const char *text, UINT32 size, UINT32 color)
{
    return draw_native(handle, x, y, text, size, color, XTEXT_FONT_BOLD, NULL, NULL);
}

extern "C" INT64 xapi_DrawTextLightl(HDLE handle, INT32 x, INT32 y, const char *text, UINT32 size, UINT32 color,
                                     UINT32 *width)
{
    if (!width) return -22;
    return draw_native(handle, x, y, text, size, color, XTEXT_FONT_LIGHT, NULL, width);
}

extern "C" INT64 xapi_DrawTextBoldl(HDLE handle, INT32 x, INT32 y, const char *text, UINT32 size, UINT32 color,
                                    UINT32 *width)
{
    if (!width) return -22;
    return draw_native(handle, x, y, text, size, color, XTEXT_FONT_BOLD, NULL, width);
}

extern "C" INT64 xapi_CalcTextWidthLight(const char *text, UINT32 size)
{
    return measure_width(text, size, XTEXT_FONT_LIGHT, NULL);
}

extern "C" INT64 xapi_CalcTextWidthBold(const char *text, UINT32 size)
{
    return measure_width(text, size, XTEXT_FONT_BOLD, NULL);
}

extern "C" INT64 xapi_LoadTextSpecify(const char *name, XTTF *font)
{
    if (!name || !font) return -22;
    XTextRequestV2 request = {};
    request.base.size      = sizeof(request);
    request.base.version   = XTEXT_VERSION_SPECIFY;
    request.base.operation = XTEXT_LOAD_FONT;
    request.base.text      = (UINT64)name;
    request.base.result    = (UINT64)font;
    return (INT64)enter_syscall(XAPI_TEXT_LAYOUT, (UINT64)&request, 0, 0, 0, 0, 0);
}

extern "C" INT64 xapi_UninstallTextSpecify(XTTF *font)
{
    if (!font) return -22;
    XTextRequestV2 request = {};
    request.base.size      = sizeof(request);
    request.base.version   = XTEXT_VERSION_SPECIFY;
    request.base.operation = XTEXT_UNLOAD_FONT;
    request.base.result    = (UINT64)font;
    return (INT64)enter_syscall(XAPI_TEXT_LAYOUT, (UINT64)&request, 0, 0, 0, 0, 0);
}

extern "C" INT64 xapi_DrawTextSpecify(HDLE handle, INT32 x, INT32 y, const char *text, UINT32 size, UINT32 color,
                                      const XTTF *font)
{
    if (!font) return -22;
    return draw_native(handle, x, y, text, size, color, XTEXT_FONT_SPECIFY, font, NULL);
}

extern "C" INT64 xapi_DrawTextSpecifyl(HDLE handle, INT32 x, INT32 y, const char *text, UINT32 size, UINT32 color,
                                       const XTTF *font, UINT32 *width)
{
    if (!font || !width) return -22;
    return draw_native(handle, x, y, text, size, color, XTEXT_FONT_SPECIFY, font, width);
}

extern "C" INT64 xapi_DrawTextSpecifyEx(HDLE handle, INT32 x, INT32 y, const char *text, const XTTF *font,
                                        const XTextStyle *style, UINT32 color, const XTextRect *clip)
{
    if (!font) return -22;
    return draw_text(handle, x, y, text, style, color, clip, font);
}

extern "C" INT64 xapi_GetTextMetricsSpecify(const XTTF *font, const XTextStyle *style, const char *text,
                                            XTextMetrics *metrics)
{
    if (!font || !style || !metrics) return -22;
    XTextRequest request = {};
    request.operation    = text ? XTEXT_MEASURE : XTEXT_GET_FONT;
    request.text         = (UINT64)text;
    request.result       = (UINT64)metrics;
    request.style        = *style;
    return submit_text(&request, font);
}

extern "C" INT64 xapi_GetTextPositionSpecify(const XTTF *font, const XTextStyle *style, const char *text,
                                             UINT32 byte_offset, INT32 *position_x)
{
    if (!font || !style || !text || !position_x) return -22;
    XTextMetrics metrics = {};
    XTextRequest request = {};
    request.operation    = XTEXT_CARET;
    request.text         = (UINT64)text;
    request.result       = (UINT64)&metrics;
    request.style        = *style;
    request.byte_offset  = byte_offset;
    INT64 result         = submit_text(&request, font);
    if (result == 0) *position_x = metrics.advance_x;
    return result;
}

extern "C" INT64 xapi_CalcTextWidthSpecify(const char *text, UINT32 size, const XTTF *font)
{
    if (!font) return -22;
    return measure_width(text, size, XTEXT_FONT_SPECIFY, font);
}

extern "C" INT64 xapi_DrawTextBaseline(HDLE handle, INT32 x, INT32 y, const char *text, const XTextStyle *style,
                                       UINT32 color, const XTextRect *clip)
{
    if (style == NULL) return -22;
    XTextStyle baseline = *style;
    baseline.anchor     = XTEXT_ANCHOR_BASELINE;
    return xapi_DrawTextEx(handle, x, y, text, &baseline, color, clip);
}

extern "C" void xapi_DrawTextTop(HDLE handle, INT32 x, INT32 y, WSTR text, UINT32 size, UINT32 color)
{
    const XTextStyle style = {XTEXT_FONT_UI, size, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
    xapi_DrawTextEx(handle, x, y, text, &style, color, NULL);
}

extern "C" void xapi_DrawMonoTextTop(HDLE handle, INT32 x, INT32 y, WSTR text, UINT32 color)
{
    const XTextStyle style = {XTEXT_FONT_MONO, 10, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
    xapi_DrawTextEx(handle, x, y, text, &style, color, NULL);
}

extern "C" void xapi_DrawTextInRect(HDLE handle, INT32 x, INT32 y, INT32 width, INT32 height, WSTR text, UINT32 size,
                                    UINT32 color)
{
    if (width <= 0 || height <= 0) return;
    const XTextStyle style = {XTEXT_FONT_UI, size, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
    XTextMetrics     metrics = {};
    if (xapi_GetTextMetrics(&style, text, &metrics) < 0) return;
    const INT64 ink_width        = (INT64)metrics.ink_right - metrics.ink_left;
    const INT64 reference_height = (INT64)metrics.reference_bottom - metrics.reference_top;
    const INT64 draw_x           = (INT64)x + ((INT64)width - ink_width) / 2;
    const INT64 draw_y           = (INT64)y + ((INT64)height - reference_height) / 2;
    if (draw_x < (-2147483647LL - 1) || draw_x > 2147483647LL || draw_y < (-2147483647LL - 1) || draw_y > 2147483647LL)
        return;
    const XTextRect clip = {x, y, width, height};
    xapi_DrawTextEx(handle, (INT32)draw_x, (INT32)draw_y, text, &style, color, &clip);
}
