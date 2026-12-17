// Runs the real window manager/theme, native controls, IME and notifications.
#include <x3api.h>

#ifndef SYSTEM_CAPTION_SIZE
#define SYSTEM_CAPTION_SIZE 10
#endif

static unsigned failures;
static bool menu_observed;
static void notify_callback(UINT64, UINT64) {}

static void window_callback(UINT64 type, UINT64 first, UINT64 second)
{
    if (type != MSG_LBUTTON && type != MSG_RBUTTON && type != MSG_LBUTTONDOWN && type != MSG_LBUTTONUP) return;
    char line[160];
    snprintf(line, sizeof(line), "SYSTEM_TEXT POINTER type=%llu x=%llu y=%llu\n", type, first, second);
    xapi_OutputSerial(line);
    if (type == MSG_RBUTTON) __atomic_store_n(&menu_observed, true, __ATOMIC_RELEASE);
}
static void check(const char *name, bool pass)
{
    char line[160];
    snprintf(line, sizeof(line), "SYSTEM_TEXT %s %s\n", pass ? "PASS" : "FAIL", name);
    xapi_OutputSerial(line);
    if (!pass) ++failures;
}

static void snapshot(const char *name)
{
    char line[128];
    snprintf(line, sizeof(line), "SYSTEM_TEXT SNAPSHOT %s\n", name);
    xapi_OutputSerial(line);
    xapi_Sleep(2500);
}

static void input_mask_sample(HDLE window)
{
    const char *text = "AV中文ÁÉÅgjpq";
    const XTextStyle style = {XTEXT_FONT_UI, 10, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_BASELINE, XTEXT_REFERENCE_AUTO, 0};
    XTextMetrics metrics = {};
    check("input-mask-metrics", xapi_GetTextMetrics(&style, text, &metrics) == 0);
    const int reference_height = metrics.reference_bottom - metrics.reference_top;
    const int baseline = 2 + (21 - reference_height) / 2 - metrics.reference_top;
    XCOLOR field[450 * 25], full[450 * 80];
    xapi_ReadBuffer(window, 20, 100, 450, 25, field);
    INT64 token = xapi_BeginPaint(window, 660, 260);
    check("input-mask-private-paint", token > 0);
    if (token <= 0) return;
    HDLE surface = (HDLE)token;
    xapi_DrawRect(surface, 0, 0, 659, 259, 0xffffffff, true);
    check("input-mask-full-draw", xapi_DrawTextEx(surface, 6, 40, text, &style, 0x000000ff, NULL) == 0);
    xapi_ReadBuffer(surface, 0, 0, 450, 80, full);
    xapi_CancelPaint(window, surface);
    unsigned ink = 0, mismatch = 0, outside = 0;
    for (int y = 0; y < 80; ++y) for (int x = 0; x < 450; ++x)
    {
        XCOLOR expected = full[y * 450 + x];
        if (expected.Red == 255 && expected.Green == 255 && expected.Blue == 255) continue;
        ++ink;
        int actual_y = baseline + y - 40;
        if (actual_y < 0 || actual_y >= 25) { ++outside; continue; }
        XCOLOR actual = field[actual_y * 450 + x];
        if (actual.Red != expected.Red || actual.Green != expected.Green || actual.Blue != expected.Blue) ++mismatch;
    }
    char line[280];
    snprintf(line, sizeof(line),
             "SYSTEM_TEXT MASK {\"ink_pixels\":%u,\"mismatched_pixels\":%u,\"outside_field_pixels\":%u,\"baseline\":%d,\"ascent\":%d,\"descent\":%d}\n",
             ink, mismatch, outside, baseline, metrics.ascent, metrics.descent);
    xapi_OutputSerial(line);
}

static void selection_sample(HDLE window, UINT64 input)
{
    const char *text = "AV中文ÁÉÅgjpq";
    const XTextStyle style = {XTEXT_FONT_UI, 10, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_BASELINE, XTEXT_REFERENCE_AUTO, 0};
    XTextSelection selection = {sizeof(selection), XCLIP_ABI_VERSION, 8, 18};
    check("selection-set", xapi_TextInputSetSelection(window, input, &selection) == 0);
    INT32 start = 0, end = 0;
    check("selection-start", xapi_GetTextPosition(&style, text, 8, &start) == 0);
    check("selection-end", xapi_GetTextPosition(&style, text, 18, &end) == 0);
    XTextMetrics metrics = {};
    check("selection-metrics", xapi_GetTextMetrics(&style, text, &metrics) == 0);
    XCOLOR pixels[460 * 25];
    int width = end - start;
    if (width <= 0 || width > 460) { check("selection-width", false); return; }
    xapi_ReadBuffer(window, 26 + start, 100, width, 25, pixels);
    int first = 25, last = -1;
    for (int y = 0; y < 25; ++y) for (int x = 0; x < width; ++x)
    {
        XCOLOR value = pixels[y * width + x];
        if (value.Red == 0x99 && value.Green == 0xd9 && value.Blue == 0xea)
        {
            if (y < first) first = y;
            if (y > last) last = y;
        }
    }
    unsigned outside = 0;
    for (int y = 0; y < 25; ++y) for (int x = 0; x < width; ++x)
    {
        XCOLOR value = pixels[y * width + x];
        if ((y < first || y > last) && value.Red < 80 && value.Green < 80 && value.Blue < 80) ++outside;
    }
    check("selection-band-present", last >= first);
    char line[320];
    snprintf(line, sizeof(line),
             "SYSTEM_TEXT SELECTION {\"band_top\":%d,\"band_bottom\":%d,\"black_pixels_outside\":%u,\"ascent\":%d,\"descent\":%d,\"reference_top\":%d,\"reference_bottom\":%d}\n",
             first, last + 1, outside, metrics.ascent, metrics.descent, metrics.reference_top, metrics.reference_bottom);
    xapi_OutputSerial(line);
}

static void leading_caption_sample(HDLE window, const char *name, const char *prefix, const char *title)
{
    xapi_SetWindowTitle(window, (char *)title);
    const XTextStyle style = {XTEXT_FONT_UI, SYSTEM_CAPTION_SIZE, XTEXT_SIZE_NATIVE,
                              XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
    XTextMetrics metrics = {};
    check("leading-metrics", xapi_GetTextMetrics(&style, prefix, &metrics) == 0);
    int width = metrics.ink_right - metrics.ink_left;
    int height = metrics.ink_bottom - metrics.ink_top;
    if (width <= 0 || height <= 0 || width > 64 || height > 64) { check("leading-bounds", false); return; }
    INT64 token = xapi_BeginPaint(window, 680, 240);
    check("leading-private-paint", token > 0);
    if (token <= 0) return;
    HDLE surface = (HDLE)token;
    xapi_DrawRect(surface, 0, 0, 679, 239, 0xffffffff, true);
    check("leading-full-mask", xapi_DrawTextEx(surface, 4, 20, prefix, &style, 0x000000ff, NULL) == 0);
    XCOLOR full[64 * 64];
    xapi_ReadBuffer(surface, 4, 20 + metrics.ink_top, width, height, full);
    xapi_CancelPaint(window, surface);
    int reference_top = 6 + (20 - (metrics.reference_bottom - metrics.reference_top)) / 2;
    char line[420];
    snprintf(line, sizeof(line),
             "SYSTEM_TEXT LEAD {\"case\":\"%s\",\"x\":44,\"y\":%d,\"width\":%d,\"height\":%d,\"ink_left\":%d}\n",
             name, 32 + reference_top + metrics.ink_top, width, height, metrics.ink_left);
    xapi_OutputSerial(line);
    const char hex[] = "0123456789abcdef";
    for (int y = 0; y < height; ++y)
    {
        char row[129];
        for (int x = 0; x < width; ++x)
        {
            unsigned gray = full[y * width + x].Red;
            row[x * 2] = hex[gray >> 4]; row[x * 2 + 1] = hex[gray & 15];
        }
        row[width * 2] = 0;
        snprintf(line, sizeof(line), "SYSTEM_TEXT LEAD_ROW {\"case\":\"%s\",\"row\":%d,\"gray\":\"%s\"}\n", name, y, row);
        xapi_OutputSerial(line);
    }
    snapshot(name);
}

static void caption_sample(unsigned index, unsigned width, const char *text)
{
    const XTextStyle style = {XTEXT_FONT_UI, SYSTEM_CAPTION_SIZE, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
    XTextMetrics metrics = {}, prefix = {}, h = {};
    check("caption-metrics", xapi_GetTextMetrics(&style, text, &metrics) == 0);
    check("caption-reference-prefix", xapi_GetTextMetrics(&style, "H田", &prefix) == 0);
    check("caption-H-prefix", xapi_GetTextMetrics(&style, "H", &h) == 0);
    char line[400];
    snprintf(line, sizeof(line),
             "SYSTEM_TEXT CAPTION {\"index\":%u,\"x\":%u,\"y\":%u,\"width\":%u,\"reference_top\":%d,\"reference_bottom\":%d,\"ink_top\":%d,\"ink_bottom\":%d,\"advance\":%d,\"prefix_advance\":%d,\"h_advance\":%d}\n",
             index, 32 + index * 32, 32 + index * 32, width, metrics.reference_top, metrics.reference_bottom,
             metrics.ink_top, metrics.ink_bottom, metrics.advance_x, prefix.advance_x, h.advance_x);
    xapi_OutputSerial(line);
}

int main()
{
    XWINDOW background_config = {1280, 768, (char *)"Caption pixel background", XWIN_DESKTOP};
    HDLE background = 0;
    xapi_CreateWindow(&background, &background_config);
    check("caption-background", background != 0);
    xapi_DrawRect(background, 0, 0, 1279, 767, 0xffffffff, true);
    xapi_RefreshWindow(background);
    const char *titles[] = {"H田 Native caption Ágjpq", "H田 中文窗口 ÉAgj", "H田 small window Ågp"};
    const unsigned widths[] = {680, 440, 240};
    const unsigned heights[] = {240, 150, 100};
    HDLE windows[3] = {};
    for (unsigned i = 0; i < 3; ++i)
    {
        XWINDOW config = {widths[i], heights[i], (char *)"", XWIN_NORMAL};
        xapi_CreateWindow(&windows[i], &config);
        check("normal-window", windows[i] != 0);
        if (!windows[i]) return 2;
        xapi_DrawRect(windows[i], 0, 0, widths[i] - 1, heights[i] - 1, 0xf8fafcff, true);
        xapi_RefreshWindow(windows[i]);
    }
    snapshot("system-empty-captions");
    for (unsigned i = 0; i < 3; ++i)
    {
        xapi_SetWindowTitle(windows[i], (char *)titles[i]);
        caption_sample(i, widths[i], titles[i]);
    }
    snapshot("system-captions");
    // SetWindowTitle must publish all caption rows by itself. A later full
    // refresh is an independent check for stale descenders or fog pixels.
    for (unsigned i = 0; i < 3; ++i) xapi_RefreshWindow(windows[i]);
    snapshot("system-refreshed-captions");
    leading_caption_sample(windows[0], "system-leading-j", "j", "j 中文 Ágjpq / negative-bearing caption");
    leading_caption_sample(windows[0], "system-leading-accent", "Á", "Á 中文 gjpq / accent caption");
    leading_caption_sample(windows[0], "system-leading-bracket", "(", "(中文) H田 Ágjpq / bracket caption");
    xapi_SetWindowTitle(windows[0], (char *)"H田 Long caption 中文 Hello Agj / 0123456789 / H田 Long caption 中文 Hello Agj / 0123456789 / H田 Long caption");
    snapshot("system-long-caption");
    for (unsigned i = 3; i > 0; --i) xapi_CloseWindow(windows[i - 1]);
    xapi_CloseWindow(background);

#ifdef SYSTEM_CAPTIONS_ONLY
    xapi_OutputSerial((char *)"SYSTEM_TEXT COMPLETE failures=0\n");
    while (true) xapi_Sleep(1000);
#endif
    check("authenticate", (INT64)xapi_UserLogin((char *)"systemprobe", (char *)"SystemProbe123") == 0);
    xapi_Sleep(5000);
    XWINDOW config = {660, 260, (char *)"H田 Native IME / menus / notices", XWIN_NORMAL};
    HDLE window = 0;
    xapi_CreateWindow(&window, &config);
    check("system-window", window != 0);
    if (!window) return 3;
    xapi_DrawRect(window, 0, 0, 659, 259, 0xf6f9ffff, true);
    xapi_DrawTextInRect(window, 20, 10, 620, 32, (char *)"输入法 Chinese English Hgjpq", 12, 0x172435ff);
    xapi_Button(window, 210, 20, 50, (char *)"Apply 应用 H田");
    xapi_Button(window, 211, 240, 50, (char *)"AV gj 中文");
    UINT64 input = xapi_PutTextInputBox(window, 20, 100, 450, (char *)"AV中文ÁÉÅgjpq");
    check("native-input", input != 0);
    input_mask_sample(window);
    selection_sample(window, input);
    xapi_RefreshWindow(window);
    snapshot("system-selection");
    xapi_DeleteTextInputBox(input);
    input = xapi_PutTextInputBox(window, 20, 100, 450, (char *)"");
    RightMenuItem menu[] = {{220, (char *)"H田 中文菜单"}, {221, (char *)"English Agj"}, {222, (char *)"关闭 Close"}};
    xapi_RegisterRightButtonMenu(window, menu, 3);
    xapi_RefreshWindow(window);
    SetMsgPrcor(window, window_callback);
    xapi_OutputSerial((char *)"SYSTEM_TEXT MENU_READY x=400 y=325\n");
    for (unsigned waited = 0; waited < 200 && !__atomic_load_n(&menu_observed, __ATOMIC_ACQUIRE); ++waited)
        xapi_Sleep(50);
    check("menu-real-input", __atomic_load_n(&menu_observed, __ATOMIC_ACQUIRE));
    snapshot("system-menu");
    // Recreate the probe surface to establish keyboard/native-control focus
    // through production window creation, independent of PS/2 pointer scaling.
    xapi_CloseWindow(window);
    config.title = (char *)"H田 Native IME Chinese English";
    xapi_CreateWindow(&window, &config);
    xapi_DrawRect(window, 0, 0, 659, 259, 0xf6f9ffff, true);
    xapi_DrawTextInRect(window, 20, 10, 620, 32, (char *)"输入法 Chinese English Hgjpq", 12, 0x172435ff);
    input = xapi_PutTextInputBox(window, 20, 100, 450, (char *)"");
    xapi_RefreshWindow(window);
    XImeState state = {};
    state.size = sizeof(state); state.version = XIME_ABI_VERSION;
    check("ime-state", xapi_ImeGetState(&state) == 0);
    char line[200];
    snprintf(line, sizeof(line), "SYSTEM_TEXT IME_READY mode=%u attached=%u\n", state.mode, state.attached);
    xapi_OutputSerial(line);
    xapi_Sleep(5000);
    snapshot("system-ime");

    check("notify-callback", (INT64)xapi_SetNotifyPrcor(notify_callback) == 0);
    XApiNotificationRequest request = {};
    request.key = 71;
    request.title = (char *)"H田 中文 English Hgjpq";
    request.text = (char *)"中文和 English 第一行\nSecond line accents Égjpq";
    request.builtin_icon = XNOTIFY_ICON_INFO;
    request.action0_text = (char *)"打开 Open"; request.action0_id = 1;
    request.action1_text = (char *)"关闭 Close"; request.action1_id = 2;
    check("notification-actions", (INT64)xapi_SendNotification(&request) > 0);
    request.key = 72;
    request.title = (char *)"H田 Notification Agj";
    request.action0_text = request.action1_text = NULL;
    request.action0_id = request.action1_id = 0;
    check("notification-short", (INT64)xapi_SendNotification(&request) > 0);
    check("highlight", xapi_HighlightNotice(XHIGHLIGHT_IMPORTANT, "H田 重点栏 English Hgjpq") == 0);
    xapi_Sleep(1000);
    snapshot("system-notices");
    request.key = 71;
    request.title = (char *)"H田 iiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiii";
    request.action0_text = (char *)"打开 Open"; request.action0_id = 1;
    request.action1_text = (char *)"关闭 Close"; request.action1_id = 2;
    check("notification-long-title-update", (INT64)xapi_SendNotification(&request) > 0);
    xapi_Sleep(300);
    snapshot("system-notice-long-title");
    snprintf(line, sizeof(line), "SYSTEM_TEXT COMPLETE failures=%u\n", failures);
    xapi_OutputSerial(line);
    while (true) xapi_Sleep(1000);
}
