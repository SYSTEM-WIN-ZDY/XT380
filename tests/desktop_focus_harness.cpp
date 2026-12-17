#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "../include/xpointer.h"
#include "../include/xwindow_control.h"

enum
{
    XWIN_NORMAL, XWIN_DESKTOP, XWIN_DOCK, XWIN_FULL_SCR, XWIN_LOGIN,
    FixedSheetType, MovableSheetType, NoEdgeWindowSheetType, TopWindowSheetType,
    MSG_LBUTTON, MSG_LBUTTON_PRESS, MSG_LBUTTONUP, MSG_RBUTTON, MSG_RBUTTON_PRESS,
    MSG_MBUTTON, MSG_MBUTTON_PRESS, MSG_MOVE, MSG_ROLLER, MSG_CRL, MSG_RESIZE,
    XPOWER_REBOOT, XPOWER_SHUTDOWN,
};

struct SHEET_BUFFER { uint8_t r, g, b, a; };
struct SHEET
{
    int bx, by;
    uint32_t width, height, type;
    SHEET *next = nullptr, *front = nullptr;
    void *buffer = nullptr;
};
struct WINDOWLS
{
    SHEET *w_sheet;
    uint32_t width, height;
    uint64_t type;
    bool can_resize, can_maximize, is_maximized;
    void *WinMPf = nullptr, *w_task = nullptr;
    WINDOWLS *next = nullptr;
    uint64_t lifetime_id = 1;
    bool timed_pointer_input = false;
    bool client_decorated = false, wayland_input = false;
};
using WINDOWLSP = WINDOWLS *;
struct SHEET_INFO { uint32_t scrx, scry; SHEET *start; };
struct XWM_INFO { WINDOWLS *start; };
struct TASK_DOCK_BLOCK
{
    WINDOWLSP windowls;
    bool in_focus;
    TASK_DOCK_BLOCK *next;
};
using TDB_t = TASK_DOCK_BLOCK *;

#include "mouse_state.inc"

static SHEET background, app_sheet, other_sheet, topbar, bottom_bar, overlay, cursor;
static WINDOWLS desktop, app, other, dock_window;
static SHEET_INFO manager {800, 600, nullptr};
static XWM_INFO windows;
static SHEET_INFO *sht_img = &manager;
static XWM_INFO *xwmii = &windows;
static SHEET *desktop_ct_sheet = &background, *mouse_ct_sheet_img = &cursor;
static TASK_DOCK_BLOCK dock_app, dock_other;
static TDB_t first_dock_block = &dock_app;
static int task_dock_lock;
static bool user_dock_owns_dock_sheet;
static mouse_dec ms_dec;
static int mouse_x, mouse_y, tbx, tby, metadata_depth;
static uint8_t g_ps2_mouse_buttons, g_usb_mouse_buttons;
static int g_mouse_button_lock;
static uint64_t g_mouse_double_click_speed_ms = 500;
static unsigned caption_toggles;
static bool allow_to_flush = true, have_full_screen_app, logo_menu_is_open, g_cursor_frame_pending;
static bool g_desktop_left_pressed, g_desktop_left_dragged, g_desktop_middle_pressed, g_desktop_hovered;
static bool g_desktop_context_menu_open, modal, dropdown_open, intercept_dock, dock_capture[2];
static bool g_dock_window_menu_open;
static int g_desktop_press_x, g_desktop_press_y;
static unsigned lifts, dock_messages, dock_flushes, resizes, control_clicks;
static const int DOCK_WINDOW_MENU_ITEM_HEIGHT = 24, DOCK_WINDOW_MENU_ITEM_COUNT = 4;
static std::array<SHEET_BUFFER, 800 * 600> opaque;
static std::array<SHEET_BUFFER, 80 * 70> overlay_pixels;
struct Message { uint64_t type, x, y; void *target; };
static std::vector<Message> messages;

static void spin_lock(int *) { assert(metadata_depth == 0); ++metadata_depth; }
static void spin_unlock(int *) { assert(metadata_depth == 1); --metadata_depth; }
static void lock_sheet_manager() { spin_lock(nullptr); }
static void unlock_sheet_manager() { spin_unlock(nullptr); }
static bool is_valid_gui_ptr(const void *p) { return p != nullptr; }
static bool is_valid_sheet_buffer(const void *p) { return p != nullptr; }
static uint64_t get_physical_memory_offset() { return 0; }
static void flush_task_dock() { assert(metadata_depth == 0); ++dock_flushes; }
static void window_lifetime_lock() { assert(metadata_depth == 0); }
static void window_lifetime_unlock() { assert(metadata_depth == 0); }
static bool sheet_contains(SHEET_INFO *, SHEET *s)
{
    for (SHEET *p = manager.start; p; p = p->next)
        if (s == p) return true;
    return false;
}
static SHEET *get_sheet(SHEET_INFO *, SHEET *s) { return s; }
static WINDOWLS *find_window_by_exe_path(XWM_INFO *, const char *) { return nullptr; }
static void do_message(uint64_t type, uint64_t x, uint64_t y, void *callback, void *)
{
    assert(metadata_depth == 0);
    messages.push_back({type, x, y, callback});
}
static void lift_sheet(SHEET_INFO *, SHEET *s) { assert(s != &background && metadata_depth == 0); ++lifts; }
static int get_mouse_x() { return mouse_x; }
static int get_mouse_y() { return mouse_y; }
static int get_mouse_scroll() { int n = ms_dec.scroll; ms_dec.scroll = 0; return n; }
static int getBX(SHEET_INFO *, SHEET *s) { return s->bx; }
static int getBY(SHEET_INFO *, SHEET *s) { return s->by; }
static int getXsize(SHEET_INFO *, SHEET *s) { return s->width; }
static int getYsize(SHEET_INFO *, SHEET *s) { return s->height; }
static int abs_int(int n) { return std::abs(n); }
static uint64_t nanoTime() { static uint64_t now; return now += 1000000ULL; }
static bool is_point_in_window(WINDOWLS *w, int x, int y)
{
    SHEET *s = w->w_sheet;
    return x >= s->bx && y >= s->by && x < s->bx + (int)s->width && y < s->by + (int)s->height;
}
static bool window_titlebar_hit(WINDOWLS *w, int x, int y)
{
    return w->type == XWIN_NORMAL && x > w->w_sheet->bx + 12 && x < w->w_sheet->bx + 100 &&
           y > w->w_sheet->by + 4 && y < w->w_sheet->by + 27;
}
static SHEET *found_sheet_movable(SHEET_INFO *, int x, int y)
{
    if (window_titlebar_hit(&app, x, y)) return &app_sheet;
    if (window_titlebar_hit(&other, x, y)) return &other_sheet;
    return nullptr;
}
static bool resize_window_sheet_preserving_content(XWM_INFO *, SHEET_INFO *, WINDOWLS *w,
                                                    int x, int y, uint32_t width, uint32_t height)
{
    ++resizes;
    w->w_sheet->bx = x; w->w_sheet->by = y;
    w->width = width; w->height = height;
    w->w_sheet->width = width + 24; w->w_sheet->height = height + 47;
    return true;
}
static bool graphics_permissions_mouse() { return modal; }
static bool dropdown_intercepts_input() { return dropdown_open; }
static bool dropdown_pointer(int, int, uint8_t, uint8_t, int) { return true; }
static bool send_dock_mouse_message(uint64_t, uint64_t, uint64_t) { ++dock_messages; return true; }
static bool task_dock_pointer(int x, int y, unsigned button, bool pressed, WINDOWLSP *)
{
    // The dock's production capture/layout is exercised separately. Model its
    // consumption boundary and an activation occurring on release here.
    bool hit = intercept_dock && x >= 200 && x < 264 && y >= 513;
    if (pressed) { dock_capture[button - 1] = hit; return hit; }
    bool saved = dock_capture[button - 1];
    dock_capture[button - 1] = false;
    if (saved && hit) ms_dec.sht_now = &other_sheet;
    return saved;
}
static void move_mouse(SHEET_INFO *, SHEET *s, int x, int y) { s->bx = x; s->by = y; }
static void process_click_event(SHEET *, int, int) { ++control_clicks; }
static bool handle_dock_window_menu_click(int, int)
{
    if (!g_dock_window_menu_open) return false;
    g_dock_window_menu_open = false;
    return true;
}

#define VOID_ADAPTER(name) template<class... T> static void name(T...) {}
#define FALSE_ADAPTER(name) template<class... T> static bool name(T...) { return false; }
VOID_ADAPTER(hide_snap_preview) VOID_ADAPTER(update_mouse_cursor_shape)
VOID_ADAPTER(refresh_part_sheet_deferred_or_now) VOID_ADAPTER(refresh_two_rects_deferred_or_now)
VOID_ADAPTER(update_hover_resize_cursor) VOID_ADAPTER(graphics_clipboard_pointer)
VOID_ADAPTER(graphics_pointer_focus_changing) VOID_ADAPTER(send_wayland_pointer)
VOID_ADAPTER(graphics_animation_cancel_position) VOID_ADAPTER(process_scroll_bar_mouse_down_event)
VOID_ADAPTER(process_scroll_bar_mouse_up_event) VOID_ADAPTER(process_scroll_bar_drag_event)
VOID_ADAPTER(process_scroll_bar_click_event) VOID_ADAPTER(process_text_input_box_click_event)
VOID_ADAPTER(process_right_button_click_event) VOID_ADAPTER(close_window_and_task)
VOID_ADAPTER(minimize_window) VOID_ADAPTER(snap_window_on_drag_release)
VOID_ADAPTER(close_dock_window_menu) VOID_ADAPTER(draw_dock_window_menu) VOID_ADAPTER(close_menu)
VOID_ADAPTER(delete_logo_menu) VOID_ADAPTER(draw_logo_menu) VOID_ADAPTER(do_xapi_PowerAction)
VOID_ADAPTER(xj380_launch_control_center) VOID_ADAPTER(try_write_serial_fmt)
VOID_ADAPTER(clamp_drag_window_position) VOID_ADAPTER(apply_pending_window_move)
FALSE_ADAPTER(dropdown_scroll) FALSE_ADAPTER(task_dock_scroll) FALSE_ADAPTER(graphics_ime_pointer)
FALSE_ADAPTER(graphics_ime_hit) FALSE_ADAPTER(toast_manager_handle_mouse_click)
#undef VOID_ADAPTER
#undef FALSE_ADAPTER
static void toggle_window_maximized(XWM_INFO *, SHEET_INFO *, WINDOWLS *) { ++caption_toggles; }
static bool sheet_cursor_is_separate() { return false; }

#include "mouse_production.inc"

static void reset(bool include_desktop = true)
{
    opaque.fill({0, 0, 0, 255});
    overlay_pixels.fill({0, 0, 0, 255});
    background = {0, 0, 800, 600, FixedSheetType};
    app_sheet = {100, 100, 224, 197, MovableSheetType};
    other_sheet = {450, 100, 224, 197, MovableSheetType};
    topbar = {0, 0, 800, 24, FixedSheetType};
    bottom_bar = {0, 513, 800, 87, FixedSheetType};
    overlay = {30, 300, 80, 70, FixedSheetType};
    cursor = {0, 0, 1, 1, FixedSheetType};
    SHEET *layers[] = {&background, &app_sheet, &other_sheet, &bottom_bar, &topbar, &cursor};
    for (unsigned i = 0; i < 6; ++i)
    {
        layers[i]->front = i ? layers[i - 1] : nullptr;
        layers[i]->next = i < 5 ? layers[i + 1] : nullptr;
        layers[i]->buffer = opaque.data();
    }
    overlay.buffer = overlay_pixels.data();
    manager.start = &background;
    app = {&app_sheet, 200, 150, XWIN_NORMAL, true, true, false};
    other = {&other_sheet, 200, 150, XWIN_NORMAL, true, true, false};
    desktop = {&background, 800, 600, XWIN_DESKTOP, false, false, false};
    dock_window = {&topbar, 800, 24, XWIN_DOCK, false, false, false};
    WINDOWLS *registered[] = {&app, &other, &desktop, &dock_window};
    for (unsigned i = 0; i < 4; ++i)
    {
        registered[i]->WinMPf = registered[i];
        registered[i]->w_task = registered[i];
        registered[i]->next = i < 3 ? registered[i + 1] : nullptr;
    }
    if (!include_desktop) other.next = &dock_window;
    windows.start = &app;
    dock_app = {&app, true, &dock_other};
    dock_other = {&other, false, nullptr};
    ms_dec = {};
    ms_dec.sht_now = &app_sheet;
    mouse_x = mouse_y = tbx = tby = 0;
    g_ps2_mouse_buttons = g_usb_mouse_buttons = 0;
    g_desktop_left_pressed = g_desktop_left_dragged = g_desktop_middle_pressed = g_desktop_hovered = false;
    g_desktop_context_menu_open = modal = dropdown_open = intercept_dock = have_full_screen_app = false;
    g_dock_window_menu_open = false;
    dock_capture[0] = dock_capture[1] = false;
    lifts = dock_messages = dock_flushes = resizes = control_clicks = 0;
    messages.clear();
    caption_toggles = 0;
}

static unsigned count(WINDOWLS *target, uint64_t type)
{
    return std::count_if(messages.begin(), messages.end(), [=](const Message &m) {
        return m.target == target && m.type == type;
    });
}

static void report(int x, int y, uint8_t buttons)
{
    mouse_x = x; mouse_y = y;
    mouse_update_button_source(&g_ps2_mouse_buttons, buttons);
    process_mouse_info();
    assert(metadata_depth == 0);
}

int main()
{
    reset();
    report(50, 400, 1);
    assert(ms_dec.sht_now == &background && !dock_app.in_focus && !dock_other.in_focus);
    assert(count(&desktop, MSG_LBUTTON_PRESS) == 1 && lifts == 0 && control_clicks == 0);
    report(50, 400, 0);
    assert(ms_dec.sht_now == &background && count(&desktop, MSG_LBUTTON) == 1);
    assert(count(&desktop, MSG_LBUTTON_PRESS) == 1 && control_clicks == 0 && background.next == &app_sheet);
    messages.clear();
    report(60, 400, 0);
    assert(count(&desktop, MSG_MOVE) == 1 && ms_dec.sht_now == &background);

    // A desktop drag crossing an app titlebar retains its focus and ownership.
    report(50, 400, 1);
    report(150, 115, 1);
    assert(ms_dec.sht_now == &background && !ms_dec.win_move_lock && !ms_dec.win_resize_lock);
    assert(!dock_app.in_focus && !dock_other.in_focus);
    report(150, 115, 0);
    assert(ms_dec.sht_now == &background && count(&app, MSG_LBUTTON) == 0);
    report(160, 180, 1);
    report(160, 180, 0);
    assert(ms_dec.sht_now == &app_sheet && dock_app.in_focus && !dock_other.in_focus);
    assert(count(&app, MSG_LBUTTON_PRESS) == 1 && count(&app, MSG_LBUTTONUP) == 1 && count(&app, MSG_LBUTTON) == 1);

    // Releasing outside a window sends its UP edge and preserves focus.
    reset();
    report(160, 180, 1);
    report(50, 400, 0);
    assert(ms_dec.sht_now == &app_sheet && count(&app, MSG_LBUTTONUP) == 1 && count(&app, MSG_LBUTTON) == 0);
    report(160, 180, 1);
    ms_dec.sht_now = &other_sheet;
    focus_window_dock(&other);
    report(160, 180, 0);
    assert(ms_dec.sht_now == &other_sheet && dock_other.in_focus);

    // The shell bar keeps input away from both desktop and an underlying app.
    reset();
    report(600, 10, 1);
    report(600, 10, 0);
    assert(ms_dec.sht_now == &app_sheet && dock_app.in_focus && dock_messages == 1);
    assert(count(&desktop, MSG_LBUTTON) == 0 && count(&app, MSG_LBUTTON) == 0);
    intercept_dock = true;
    report(220, 550, 1);
    report(220, 550, 0);
    assert(ms_dec.sht_now == &other_sheet && count(&desktop, MSG_LBUTTON) == 0);
    reset();
    report(700, 550, 1); report(700, 550, 0);
    report(600, 10, 2); report(600, 10, 0);
    report(600, 10, 4); report(600, 10, 0);
    assert(ms_dec.sht_now == &app_sheet && dock_app.in_focus);
    assert(count(&desktop, MSG_LBUTTON) == 0 && count(&desktop, MSG_RBUTTON) == 0 &&
           count(&desktop, MSG_MBUTTON) == 0 && !g_desktop_context_menu_open);

    reset();
    g_dock_window_menu_open = true;
    report(50, 400, 1); report(50, 400, 0);
    assert(ms_dec.sht_now == &app_sheet && !g_dock_window_menu_open);
    assert(count(&desktop, MSG_LBUTTON_PRESS) == 0 && count(&desktop, MSG_LBUTTON) == 0);
    g_dock_window_menu_open = true;
    report(500, 180, 1); report(500, 180, 0);
    assert(ms_dec.sht_now == &app_sheet && count(&other, MSG_LBUTTON_PRESS) == 0 &&
           count(&other, MSG_LBUTTON) == 0 && !g_dock_window_menu_open);

    // An opaque non-window layer blocks focus; alpha-zero pixels reveal desktop.
    reset();
    overlay.front = &topbar; overlay.next = &cursor;
    topbar.next = &overlay; cursor.front = &overlay;
    assert(hit_test_sheet(&manager, 40, 320) == &overlay && found_sheetmb(&manager, 40, 320) == nullptr);
    report(40, 320, 1); report(150, 115, 1); report(150, 115, 0);
    assert(ms_dec.sht_now == &app_sheet && !ms_dec.win_move_lock && count(&app, MSG_LBUTTON) == 0);
    overlay_pixels.fill({0, 0, 0, 0});
    report(40, 320, 1); report(40, 320, 0);
    assert(ms_dec.sht_now == &background && count(&desktop, MSG_LBUTTON) == 1);
    assert(hit_test_sheet(&manager, -1, 100) == nullptr && hit_test_sheet(&manager, 800, 100) == nullptr);

    reset();
    opaque[80 * app_sheet.width + 60].a = 0;
    assert(hit_test_sheet(&manager, 160, 180) == &background);
    report(160, 180, 1); report(160, 180, 0);
    assert(ms_dec.sht_now == &background && count(&desktop, MSG_LBUTTON) == 1);

    reset();
    report(50, 400, 1);
    ms_dec.sht_now = &other_sheet; // A programmatic activation during icon capture.
    messages.clear();
    report(500, 180, 1);
    assert(count(&desktop, MSG_MOVE) == 1 && count(&other, MSG_MOVE) == 0);
    report(500, 180, 0);

    reset();
    report(50, 400, 2); report(50, 400, 0);
    assert(ms_dec.sht_now == &background && count(&desktop, MSG_RBUTTON_PRESS) == 1);
    assert(count(&desktop, MSG_RBUTTON) == 1 && g_desktop_context_menu_open);
    reset();
    report(50, 400, 4); report(160, 180, 0);
    assert(ms_dec.sht_now == &background && count(&desktop, MSG_MBUTTON_PRESS) == 1);
    assert(count(&desktop, MSG_MBUTTON) == 1 && count(&app, MSG_MBUTTON) == 0);
    reset();
    report(160, 180, 2);
    ms_dec.sht_now = &other_sheet;
    report(160, 180, 0);
    assert(count(&app, MSG_RBUTTON) == 1 && count(&other, MSG_RBUTTON) == 0 && ms_dec.sht_now == &other_sheet);

    // No live desktop, fullscreen, and modal input never fall back to wallpaper focus.
    reset(false);
    report(50, 400, 1); report(50, 400, 0);
    assert(ms_dec.sht_now == &app_sheet && count(&desktop, MSG_LBUTTON) == 0);
    reset(); have_full_screen_app = true;
    report(50, 400, 1); report(50, 400, 0);
    assert(ms_dec.sht_now == &app_sheet);
    reset(); modal = true;
    report(50, 400, 1); report(50, 400, 0);
    assert(ms_dec.sht_now == &app_sheet && messages.empty());
    reset(); dropdown_open = true;
    report(50, 400, 1); report(50, 400, 0);
    assert(ms_dec.sht_now == &app_sheet && count(&desktop, MSG_LBUTTON) == 0);

    // Closing a captured target before release cannot deliver to another window.
    reset(); report(160, 180, 2);
    windows.start = &other;
    ms_dec.sht_now = &other_sheet;
    report(160, 180, 0);
    assert(count(&app, MSG_RBUTTON) == 0 && count(&other, MSG_RBUTTON) == 0);
    reset();
    report(150, 115, 1); report(150, 115, 0);
    report(500, 115, 1); report(500, 115, 0);
    assert(caption_toggles == 0); // Distinct windows cannot share a pair.
    report(501, 116, 1); report(501, 116, 0);
    assert(caption_toggles == 1); // The second window's own second click is sufficient.
    std::puts("Desktop focus, one-shot messages, press ownership, alpha/overlay isolation, dock and modal routing PASS");
}
