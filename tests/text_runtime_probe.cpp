// Real user/kernel ABI, with measurement-independent screenshot assertions.
#include <x3api.h>
#include <xguiapi.h>

static unsigned failures;
static void check(const char *name, bool pass)
{
    char line[128];
    snprintf(line, sizeof(line), "TEXT_RUNTIME %s %s\n", pass ? "PASS" : "FAIL", name);
    xapi_OutputSerial(line);
    if (!pass) ++failures;
}

static void page(HDLE window, const char *name, unsigned unit)
{
    xapi_DrawRect(window, 0, 0, 1099, 549, 0xffffffff, true);
    xapi_DrawTextTop(window, 20, 12, (char *)"UI H+Han | Hello | Chinese | Mono H | Mono Hello", 12, 0x000000ff);
    const unsigned sizes[] = {8, 10, 12, 16, 24, 36};
    const int rows[] = {65, 120, 175, 230, 295, 385};
    const char *texts[] = {"H", "Hello Agj", "中文田", "H", "Hello Agj"};
    for (unsigned row = 0; row < 6; ++row) {
        for (unsigned col = 0; col < 5; ++col) {
            XTextStyle style = {col >= 3 ? XTEXT_FONT_MONO : XTEXT_FONT_UI, sizes[row], unit,
                                XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
            XTextMetrics metrics = {};
            check("measure", xapi_GetTextMetrics(&style, texts[col], &metrics) == 0);
            int x = 20 + col * 210, y = rows[row];
            xapi_DrawLine(window, x, y, x + 199, y, 0x99ddddff);
            const XTextRect cell = {x, 0, 199, 550};
            check("draw", xapi_DrawTextEx(window, x, y, texts[col], &style, 0x000000ff, &cell) == 0);
            char line[360];
            snprintf(line, sizeof(line),
                     "TEXT_RUNTIME SAMPLE {\"page\":\"%s\",\"row\":%u,\"col\":%u,\"x\":%d,\"y\":%d,\"size\":%u,\"font\":%u,\"unit\":%u,\"ref_top\":%d,\"ref_bottom\":%d,\"ink_top\":%d,\"ink_bottom\":%d,\"advance\":%d}\n",
                     name, row, col, x, y, sizes[row], style.font, unit, metrics.reference_top,
                     metrics.reference_bottom, metrics.ink_top, metrics.ink_bottom, metrics.advance_x);
            xapi_OutputSerial(line);
        }
    }
    xapi_RefreshWindow(window);
    char marker[128]; snprintf(marker, sizeof(marker), "TEXT_RUNTIME SNAPSHOT %s\n", name);
    xapi_OutputSerial(marker);
    xapi_Sleep(2500);
}

static void clip_test(HDLE window)
{
    XTextStyle style = {XTEXT_FONT_UI, 24, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_BASELINE, XTEXT_REFERENCE_AUTO, 0};
    const char *text = "AV To 中文 Agj É AV To";
    xapi_DrawRect(window, 0, 0, 599, 199, 0xffffffff, true);
    check("full-signed-draw", xapi_DrawTextEx(window, -9, 70, text, &style, 0x000000ff, NULL) == 0);
    XCOLOR original[240 * 100];
    xapi_ReadBuffer(window, 0, 0, 240, 100, original);
    xapi_DrawRect(window, 0, 0, 599, 199, 0xffffffff, true);
    XTextRect clip = {17, 30, 113, 48};
    check("clip-signed-draw", xapi_DrawTextEx(window, -9, 70, text, &style, 0x000000ff, &clip) == 0);
    XCOLOR cropped[240 * 100];
    xapi_ReadBuffer(window, 0, 0, 240, 100, cropped);
    bool same = true;
    for (int y = 0; y < 100; ++y) for (int x = 0; x < 240; ++x) {
        XCOLOR expected = {255, 255, 255};
        if (x >= 17 && x < 130 && y >= 30 && y < 78) expected = original[y * 240 + x];
        XCOLOR actual = cropped[y * 240 + x];
        if (actual.Red != expected.Red || actual.Green != expected.Green || actual.Blue != expected.Blue) same = false;
    }
    check("clip-is-full-run-crop", same);
    // Both legacy APIs must agree, including packed x and logical advance.
    xapi_DrawRect(window, 0, 0, 599, 199, 0xffffffff, true);
    unsigned width = 0;
    xapi_DrawText(window, 23, 20, (char *)"Hello AV", 16, 0x000000ff);
    xapi_DrawTextl(window, 23, 100, (char *)"Hello AV", 16, 0x000000ff, &width);
    XTextMetrics metrics = {};
    style.size = 16;
    check("legacy-width-query", xapi_GetTextMetrics(&style, "Hello AV", &metrics) == 0 && width == (unsigned)metrics.advance_x);
    XCOLOR upper[200 * 60], lower[200 * 60];
    xapi_ReadBuffer(window, 0, 0, 200, 60, upper);
    xapi_ReadBuffer(window, 0, 80, 200, 60, lower);
    check("legacy-packed-x-pixel-equality", memcmp(upper, lower, sizeof(upper)) == 0);
    xapi_DrawRect(window, 0, 0, 599, 199, 0xffffffff, true);
    XTextStyle mono = {XTEXT_FONT_MONO, 10, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_LINE_TOP, XTEXT_REFERENCE_AUTO, 0};
    check("legacy-sw-metrics", xapi_GetTextMetrics(&mono, "H", &metrics) == 0);
    xapi_DrawSWText(window, 23, 20, (char *)"H", 0x000000ff);
    // The legacy SW wrapper retains y - 2 and an ink-left x origin.
    check("legacy-sw-explicit-draw", xapi_DrawTextEx(window, 23 - metrics.ink_left, 98, "H", &mono,
                                                    0x000000ff, NULL) == 0);
    xapi_ReadBuffer(window, 0, 0, 200, 60, upper);
    xapi_ReadBuffer(window, 0, 80, 200, 60, lower);
    check("legacy-sw-pixel-equality", memcmp(upper, lower, sizeof(upper)) == 0);
    xapi_RefreshWindow(window);
    xapi_OutputSerial((char *)"TEXT_RUNTIME SNAPSHOT legacy-clip\n");
    xapi_Sleep(2500);
}

static void native_controls(HDLE window)
{
    INT64 paint = xapi_BeginPaint(window, 1100, 550);
    check("controls-begin-paint", paint > 0);
    if (paint <= 0) return;
    HDLE surface = (HDLE)paint;
    xapi_DrawRect(surface, 0, 0, 1099, 549, 0xffffffff, true);
    xapi_DrawTextTop(surface, 20, 14, (char *)"Native controls: reference center, kerning caret and selection", 12,
                      0x000000ff);
    XPaintControl controls[4] = {};
    controls[0].key = 101;
    controls[0].type = XPAINT_BUTTON;
    controls[0].x = 20; controls[0].y = 60;
    strcpy(controls[0].text, "Apply 应用 H田");
    controls[1].key = 102;
    controls[1].type = XPAINT_BUTTON;
    controls[1].x = 300; controls[1].y = 60;
    strcpy(controls[1].text, "AV gj 中文");
    controls[2].key = 103;
    controls[2].type = XPAINT_TEXT_INPUT;
    controls[2].flags = XPAINT_CONTROL_FOCUS;
    controls[2].x = 20; controls[2].y = 120; controls[2].width = 500;
    strcpy(controls[2].text, "AV中文Agj");
    controls[3].key = 104;
    controls[3].type = XPAINT_TEXT_INPUT;
    controls[3].x = 20; controls[3].y = 180; controls[3].width = 500;
    strcpy(controls[3].text, "Password 中文");
    check("controls-attach-paint", xapi_PaintControls(window, surface, controls, 4) == 0);
    check("controls-publish-paint", xapi_EndPaint(window, surface) == 0);
    check("controls-native-ids", controls[2].native_id && controls[3].native_id);
    XTextSelection selection = {sizeof(selection), XCLIP_ABI_VERSION, 8, 1};
    check("controls-set-selection", xapi_TextInputSetSelection(window, controls[2].native_id, &selection) == 0);
    check("controls-password", xapi_TextInputSetFlags(window, controls[3].native_id, XTEXT_PASSWORD) == 0);
    xapi_DrawRect(window, 640, 50, 850, 100, 0x136dffff, true);
    xapi_ButtonEmp(window, 105, 650, 60, (char *)"Cancel 取消");
    XCOLOR white_button[160 * 24];
    xapi_ReadBuffer(window, 650, 60, 160, 24, white_button);
    bool button_visible = false;
    for (unsigned i = 0; i < 160 * 24; ++i)
        if (white_button[i].Red != 0x13 || white_button[i].Green != 0x6d || white_button[i].Blue != 0xff)
            button_visible = true;
    check("controls-legacy-white-button-visible", button_visible);
    xapi_DrawTextTop(window, 20, 97, (char *)"AV selection: caret before V; following Han and descenders share baseline", 8,
                      0x000000ff);
    xapi_DrawTextTop(window, 20, 157, (char *)"Password: same calibrated baseline", 8, 0x000000ff);
    XTextStyle style = {XTEXT_FONT_UI, 10, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
    XTextMetrics metrics = {};
    INT32 position = 0;
    check("controls-caret-query", xapi_GetTextPosition(&style, controls[2].text, 1, &position) == 0);
    INT32 invalid_position = 0;
    check("controls-caret-mid-utf8-rejected", xapi_GetTextPosition(&style, controls[2].text, 3, &invalid_position) < 0);
    check("controls-font-metrics", xapi_GetTextMetrics(&style, controls[2].text, &metrics) == 0);
    int reference_height = metrics.reference_bottom - metrics.reference_top;
    int baseline = 122 + (21 - reference_height) / 2 - metrics.reference_top;
    int top = baseline + metrics.reference_top - 1;
    int bottom = baseline + metrics.reference_bottom;
    if (top < 123) top = 123;
    if (bottom > 141) bottom = 141;
    XCOLOR caret = {};
    xapi_ReadBuffer(window, 26 + position, (top + bottom) / 2, 1, 1, &caret);
    check("controls-caret-render-position", caret.Red == 0x13 && caret.Green == 0x6d && caret.Blue == 0xff);
    char line[256];
    snprintf(line, sizeof(line),
             "TEXT_RUNTIME CONTROL {\"x\":20,\"y\":120,\"width\":500,\"height\":24,\"caret_x\":%d,\"baseline\":%d,\"reference_height\":%d}\n",
             26 + position, baseline, reference_height);
    xapi_OutputSerial(line);
    xapi_RefreshWindow(window);
    xapi_OutputSerial((char *)"TEXT_RUNTIME SNAPSHOT native-controls\n");
    xapi_Sleep(2500);
}

int main()
{
    XWINDOW config = {1100, 550, (char *)"Text alignment ABI", XWIN_LOGIN};
    HDLE full = 0;
    xapi_CreateWindow(&full, &config);
    if (!full) return 2;
    page(full, "native-login", XTEXT_SIZE_NATIVE);
    page(full, "em-login", XTEXT_SIZE_EM_PIXELS);
    xapi_CloseWindow(full);
    config.sets = XWIN_NORMAL;
    HDLE normal = 0;
    xapi_CreateWindow(&normal, &config);
    if (!normal) return 3;
    page(normal, "native-window", XTEXT_SIZE_NATIVE);
    clip_test(normal);
    native_controls(normal);
    char line[96]; snprintf(line, sizeof(line), "TEXT_RUNTIME DONE %s failures=%u\n", failures ? "FAIL" : "PASS", failures);
    xapi_OutputSerial(line);
    while (true) xapi_Sleep(1000);
}
