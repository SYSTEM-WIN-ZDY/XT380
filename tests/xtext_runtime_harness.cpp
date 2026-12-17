#include "../user/xapi/include/xguiapi.h"

static XTextRequest captured;
static unsigned calls;
static UINT64 captured_font;
static INT64 syscall_result;

extern "C" uint64_t enter_syscall(uint64_t number, uint64_t first, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
    if (number != XAPI_TEXT_LAYOUT) return (uint64_t)-22;
    captured = *(const XTextRequest *)first;
    captured_font = captured.version == XTEXT_VERSION_SPECIFY ? ((const XTextRequestV2 *)first)->font_handle : 0;
    ++calls;
    if (syscall_result) return (uint64_t)syscall_result;
    if (captured.operation == XTEXT_LOAD_FONT)
    {
        *(XTTF *)captured.result = {sizeof(XTTF), XTTF_VERSION, 1234, XTEXT_FONT_BOLD, 0, 22271868};
        return 0;
    }
    if (captured.operation == XTEXT_UNLOAD_FONT)
    {
        *(XTTF *)captured.result = {};
        return 0;
    }
    if (captured.result)
    {
        XTextMetrics *metrics = (XTextMetrics *)captured.result;
        *metrics = {};
        metrics->size = sizeof(*metrics);
        metrics->version = XTEXT_VERSION;
        metrics->ascent = 15;
        metrics->descent = 5;
        metrics->reference_top = -12;
        metrics->reference_bottom = 0;
        metrics->advance_x = 20;
        metrics->ink_left = 2;
        metrics->ink_right = 18;
    }
    return 0;
}

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)

int main()
{
    const XTextStyle style = {XTEXT_FONT_UI, 16, XTEXT_SIZE_EM_PIXELS, XTEXT_ANCHOR_BASELINE,
                              XTEXT_REFERENCE_AUTO, 0};
    XTextMetrics metrics = {};
    CHECK(xapi_GetTextMetrics(&style, NULL, &metrics) == 0);
    CHECK(captured.size == sizeof(captured) && captured.version == XTEXT_VERSION);
    CHECK(captured.operation == XTEXT_GET_FONT && captured.text == 0 && metrics.ascent == 15);
    CHECK(xapi_GetTextMetrics(&style, "Ag中", &metrics) == 0);
    CHECK(captured.operation == XTEXT_MEASURE && captured.text != 0 && metrics.advance_x == 20);

    INT32 caret_x = 0;
    CHECK(xapi_GetTextPosition(&style, "AV中", 2, &caret_x) == 0);
    CHECK(captured.operation == XTEXT_CARET && captured.byte_offset == 2 && caret_x == 20);

    const XTextRect clip = {-5, 7, 90, 24};
    CHECK(xapi_DrawTextEx(42, -9, 17, "Ag中", &style, 0x11223344, &clip) == 0);
    CHECK(captured.operation == XTEXT_DRAW && captured.handle == 42);
    CHECK(captured.x == -9 && captured.y == 17 && captured.flags == XTEXT_CLIP);
    CHECK(captured.clip_x == -5 && captured.clip_y == 7 && captured.clip_width == 90 && captured.clip_height == 24);
    CHECK(captured.color == 0x44112233 && captured.style.unit == XTEXT_SIZE_EM_PIXELS);
    CHECK(captured.style.anchor == XTEXT_ANCHOR_BASELINE);

    xapi_DrawTextTop(42, 3, 5, (char *)"Ag中", 10, 0x778899ff);
    CHECK(captured.flags == XTEXT_INK_LEFT && captured.style.font == XTEXT_FONT_UI);
    CHECK(captured.style.unit == XTEXT_SIZE_NATIVE && captured.style.anchor == XTEXT_ANCHOR_REFERENCE);
    CHECK(captured.x == 3 && captured.y == 5 && captured.color == 0xff778899);
    XTextStyle reference = style;
    reference.anchor = XTEXT_ANCHOR_REFERENCE;
    CHECK(xapi_DrawTextBaseline(42, 3, 23, "Ag中", &reference, 0x778899ff, NULL) == 0);
    CHECK(captured.style.anchor == XTEXT_ANCHOR_BASELINE && captured.flags == 0 && captured.y == 23);
    xapi_DrawMonoTextTop(42, 4, 8, (char *)"Ag中", 0x778899ff);
    CHECK(captured.style.font == XTEXT_FONT_MONO && captured.style.size == 10 && captured.y == 8);

    xapi_DrawTextInRect(42, 10, 20, 60, 30, (char *)"Ag中", 10, 0xffffffff);
    CHECK(captured.x == 32 && captured.y == 29 && captured.clip_width == 60 && captured.clip_height == 30);
    CHECK(captured.flags == (XTEXT_CLIP | XTEXT_INK_LEFT));
    const unsigned before = calls;
    CHECK(xapi_GetTextMetrics(NULL, "x", &metrics) == -22);
    CHECK(xapi_DrawTextEx(42, 0, 0, NULL, &style, 0, NULL) == -22);
    xapi_DrawTextInRect(42, 0, 0, 0, 30, (char *)"x", 10, 0);
    CHECK(calls == before);

    CHECK(xapi_DrawTextLight(42, -4, 8, "中文 Light", 12, 0x11223344) == 0);
    CHECK(captured.style.font == XTEXT_FONT_LIGHT && captured.style.anchor == XTEXT_ANCHOR_LINE_TOP);
    CHECK(captured.flags == XTEXT_INK_LEFT && captured.x == -4 && captured.color == 0x44112233);
    CHECK(xapi_DrawTextBold(42, 4, 8, "中文 Bold", 12, 0x11223344) == 0);
    CHECK(captured.style.font == XTEXT_FONT_BOLD);
    UINT32 width = 99;
    CHECK(xapi_DrawTextLightl(42, 4, 8, "x", 12, 0, &width) == 0 && width == 20);
    CHECK(captured.result && captured.style.font == XTEXT_FONT_LIGHT);
    CHECK(xapi_DrawTextBoldl(42, 4, 8, "x", 12, 0, &width) == 0 && width == 20);
    CHECK(captured.style.font == XTEXT_FONT_BOLD);
    CHECK(xapi_CalcTextWidthLight("x", 12) == 20 && captured.style.font == XTEXT_FONT_LIGHT);
    CHECK(xapi_CalcTextWidthBold("x", 12) == 20 && captured.style.font == XTEXT_FONT_BOLD);

    XTTF font = {};
    CHECK(xapi_LoadTextSpecify("XJ380B.ttf", &font) == 0 && font.handle == 1234);
    CHECK(captured.version == XTEXT_VERSION_SPECIFY && captured.size == sizeof(XTextRequestV2));
    CHECK(captured.operation == XTEXT_LOAD_FONT && captured.result == (UINT64)&font);
    CHECK(xapi_DrawTextSpecify(42, -3, 9, "中", 12, 0x11223344, &font) == 0);
    CHECK(captured_font == 1234 && captured.style.font == XTEXT_FONT_SPECIFY);
    CHECK(captured.style.anchor == XTEXT_ANCHOR_LINE_TOP && captured.flags == XTEXT_INK_LEFT);
    CHECK(xapi_DrawTextSpecifyEx(42, -9, 17, "Ag中", &font, &style, 0x11223344, &clip) == 0);
    CHECK(captured_font == 1234 && captured.style.anchor == XTEXT_ANCHOR_BASELINE && captured.flags == XTEXT_CLIP);
    CHECK(captured.clip_x == -5 && captured.color == 0x44112233);
    CHECK(xapi_GetTextMetricsSpecify(&font, &style, "中", &metrics) == 0 && metrics.advance_x == 20);
    CHECK(captured.operation == XTEXT_MEASURE && captured_font == 1234);
    CHECK(xapi_GetTextPositionSpecify(&font, &style, "AV中", 2, &caret_x) == 0 && caret_x == 20);
    CHECK(captured.operation == XTEXT_CARET && captured.byte_offset == 2);
    CHECK(xapi_CalcTextWidthSpecify("中", 12, &font) == 20);
    CHECK(xapi_DrawTextSpecifyl(42, 4, 8, "x", 12, 0, &font, &width) == 0 && width == 20);
    syscall_result = -12;
    width = 99;
    CHECK(xapi_DrawTextSpecifyl(42, 4, 8, "x", 12, 0, &font, &width) == -12 && width == 99);
    CHECK(xapi_CalcTextWidthSpecify("中", 12, &font) == -12);
    syscall_result = 0;
    CHECK(xapi_UninstallTextSpecify(&font) == 0 && font.handle == 0 && font.size == 0 && font.file_size == 0);
    CHECK(captured.operation == XTEXT_UNLOAD_FONT);
    const unsigned after_uninstall = calls;
    CHECK(xapi_DrawTextSpecify(42, 0, 0, "x", 12, 0, &font) == -9);
    CHECK(xapi_LoadTextSpecify(NULL, &font) == -22);
    CHECK(xapi_UninstallTextSpecify(NULL) == -22);
    CHECK(xapi_DrawTextSpecifyl(42, 0, 0, "x", 12, 0, NULL, &width) == -22);
    CHECK(xapi_DrawTextBoldl(42, 0, 0, "x", 12, 0, NULL) == -22);
    CHECK(calls == after_uninstall);
    return 0;
}
