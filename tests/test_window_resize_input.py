"""Exercise production mouse gestures against an in-memory window and drawing adapters."""

from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest

from test_graphics_mouse_input import function_source


ROOT = Path(__file__).resolve().parents[1]

PREFIX = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <vector>
#include "../include/xpointer.h"
#include "../include/xwindow_control.h"
enum { XWIN_NORMAL, XWIN_DESKTOP, XWIN_DOCK, FixedSheetType, MovableSheetType,
       NoEdgeWindowSheetType, TopWindowSheetType, MSG_LBUTTON, MSG_LBUTTON_PRESS, MSG_LBUTTONUP,
       MSG_RBUTTON, MSG_MBUTTON, MSG_MOVE, MSG_ROLLER, MSG_CRL, MSG_RESIZE,
       XPOWER_REBOOT, XPOWER_SHUTDOWN, MSG_WAYLAND_MOTION, MSG_WAYLAND_LEAVE, MSG_WAYLAND_BUTTON,
       MSG_WAYLAND_AXIS };
struct SHEET {
    int bx, by, width, height, type;
    SHEET *next = nullptr, *front = nullptr;
};
struct WINDOWLS {
    SHEET *w_sheet;
    uint32_t width, height;
    int type;
    bool can_resize, can_maximize, is_maximized;
    void *WinMPf = nullptr, *w_task = nullptr;
    uint64_t lifetime_id = 1;
    bool timed_pointer_input = false;
    bool client_decorated = false, wayland_input = false, wayland_pointer_focused = false;
    uint8_t wayland_pointer_buttons = 0;
    WINDOWLS *next = nullptr;
};
using WINDOWLSP = WINDOWLS *;
struct SHEET_INFO { int scrx, scry; SHEET *start; };
"""

ADAPTERS = r"""
static SHEET sheet;
static WINDOWLS window;
static SHEET_INFO manager {800, 600, &sheet};
static SHEET_INFO *sht_img = &manager;
static SHEET *mouse_ct_sheet_img;
static SHEET *desktop_ct_sheet;
static struct { WINDOWLS *start; } wm {&window};
static auto *xwmii = &wm;
static mouse_dec ms_dec {};
static int mouse_x, mouse_y, tbx, tby;
static uint8_t g_ps2_mouse_buttons, g_usb_mouse_buttons;
static int g_mouse_button_lock;
static uint64_t g_mouse_double_click_speed_ms = 500;
static bool allow_to_flush = true, have_full_screen_app, logo_menu_is_open, g_cursor_frame_pending;
static bool g_desktop_left_pressed, g_desktop_left_dragged, g_desktop_middle_pressed;
static bool g_desktop_context_menu_open;
static bool g_dock_window_menu_open;
static int g_desktop_press_x, g_desktop_press_y;
static const int DOCK_WINDOW_MENU_ITEM_HEIGHT = 24, DOCK_WINDOW_MENU_ITEM_COUNT = 4;
static bool intercept_press;
static bool permission_dialog_active;
static bool graphics_permissions_active() { return permission_dialog_active; }
static unsigned resizes, caption_closes, caption_toggles, caption_minimizes;
struct WaylandEvent { uint64_t type; int64_t high, low; };
static std::vector<WaylandEvent> wayland;
static void do_message_unfiltered(uint64_t type, uint64_t high, uint64_t low, void *, void *)
{
    wayland.push_back({type, int64_t(high), int64_t(low)});
}

// Drawing and unrelated overlays are adapters; gesture dispatch and resize geometry stay production code.
#define VOID_ADAPTER(name) template<class... T> static void name(T...) {}
#define FALSE_ADAPTER(name) template<class... T> static bool name(T...) { return false; }
VOID_ADAPTER(spin_lock) VOID_ADAPTER(spin_unlock)
VOID_ADAPTER(window_lifetime_lock) VOID_ADAPTER(window_lifetime_unlock)
VOID_ADAPTER(hide_snap_preview) VOID_ADAPTER(lift_sheet) VOID_ADAPTER(focus_window_dock)
VOID_ADAPTER(update_mouse_cursor_shape) VOID_ADAPTER(refresh_part_sheet_deferred_or_now)
VOID_ADAPTER(refresh_two_rects_deferred_or_now) VOID_ADAPTER(update_hover_resize_cursor)
VOID_ADAPTER(send_desktop_pointer_move) VOID_ADAPTER(send_wayland_pointer)
VOID_ADAPTER(graphics_pointer_focus_changing)
VOID_ADAPTER(graphics_clipboard_pointer) VOID_ADAPTER(graphics_animation_cancel_position)
VOID_ADAPTER(process_scroll_bar_mouse_down_event) VOID_ADAPTER(process_scroll_bar_mouse_up_event)
VOID_ADAPTER(process_scroll_bar_drag_event) VOID_ADAPTER(process_scroll_bar_click_event)
VOID_ADAPTER(process_click_event) VOID_ADAPTER(process_text_input_box_click_event)
VOID_ADAPTER(process_right_button_click_event) VOID_ADAPTER(snap_window_on_drag_release)
VOID_ADAPTER(close_dock_window_menu) VOID_ADAPTER(draw_dock_window_menu) VOID_ADAPTER(close_menu)
VOID_ADAPTER(delete_logo_menu) VOID_ADAPTER(draw_logo_menu) VOID_ADAPTER(do_xapi_PowerAction)
VOID_ADAPTER(xj380_launch_control_center) VOID_ADAPTER(try_write_serial_fmt) VOID_ADAPTER(move_mouse)
VOID_ADAPTER(process_right_button_press) VOID_ADAPTER(process_middle_button_press) VOID_ADAPTER(do_message)
FALSE_ADAPTER(dropdown_intercepts_input) FALSE_ADAPTER(dropdown_pointer) FALSE_ADAPTER(dropdown_scroll)
FALSE_ADAPTER(task_dock_pointer) FALSE_ADAPTER(task_dock_scroll) FALSE_ADAPTER(graphics_permissions_mouse)
FALSE_ADAPTER(toast_manager_handle_mouse_click) FALSE_ADAPTER(handle_dock_window_menu_click)
FALSE_ADAPTER(open_desktop_context_menu) FALSE_ADAPTER(send_dock_mouse_message)
FALSE_ADAPTER(send_desktop_mouse_message)
#undef VOID_ADAPTER
#undef FALSE_ADAPTER
static void close_window_and_task(void *, SHEET_INFO *, WINDOWLS *) { ++caption_closes; }
static void toggle_window_maximized(void *, SHEET_INFO *, WINDOWLS *) { ++caption_toggles; }
static void minimize_window(void *, SHEET_INFO *, WINDOWLS *) { ++caption_minimizes; }

static int get_mouse_x() { return mouse_x; }
static int get_mouse_y() { return mouse_y; }
static int get_mouse_scroll() { int n = ms_dec.scroll; ms_dec.scroll = 0; return n; }
static int getBX(SHEET_INFO *, SHEET *s) { return s->bx; }
static int getBY(SHEET_INFO *, SHEET *s) { return s->by; }
static int getXsize(SHEET_INFO *, SHEET *s) { return s->width; }
static int getYsize(SHEET_INFO *, SHEET *s) { return s->height; }
static int abs_int(int n) { return std::abs(n); }
static uint64_t nanoTime() { static uint64_t now; return now += 1000000000ULL; }
static bool graphics_ime_pointer(int, int, bool down) { return intercept_press && down; }
static bool window_contains(void *, WINDOWLS *w) { return w == &window; }
static bool sheet_contains(SHEET_INFO *, SHEET *s) { return s == &sheet; }
static SHEET *get_sheet(SHEET_INFO *, SHEET *s) { return s; }
static WINDOWLS *sht_found_win(void *, SHEET_INFO *, SHEET *s) { return s == &sheet ? &window : nullptr; }
static WINDOWLS *find_window_by_exe_path(void *, const char *) { return nullptr; }
static bool sheet_pixel_visible_at(SHEET *s, int x, int y)
{
    return x >= s->bx && x < s->bx + s->width && y >= s->by && y < s->by + s->height;
}
static SHEET *hit_test_sheet(SHEET_INFO *, int x, int y)
{
    return sheet_pixel_visible_at(&sheet, x, y) ? &sheet : nullptr;
}
static bool window_titlebar_hit(WINDOWLS *, int x, int y)
{
    return x > sheet.bx + 12 && x < sheet.bx + sheet.width - 100 &&
           y > sheet.by + 4 && y < sheet.by + 27;
}
static SHEET *found_sheet_movable(SHEET_INFO *, int x, int y)
{
    return window_titlebar_hit(&window, x, y) ? &sheet : nullptr;
}
static uint8_t cursor_shape_for_resize_edges(uint8_t) { return 0; }
static bool window_drag_moved_far_enough() { return true; }
static bool sheet_cursor_is_separate() { return false; }
static void clamp_drag_window_position(SHEET_INFO *, SHEET *, int *, int *) {}
static void apply_pending_window_move(bool) {}
static bool resize_window_sheet_preserving_content(void *, SHEET_INFO *, WINDOWLS *w,
                                                   int x, int y, uint32_t width, uint32_t height)
{
    ++resizes;
    w->w_sheet->bx = x; w->w_sheet->by = y;
    w->width = width; w->height = height;
    w->w_sheet->width = width + 24; w->w_sheet->height = height + 47;
    return true;
}
"""

HARNESS = r"""
static void reset()
{
    sheet = {100, 100, 224, 197, MovableSheetType};
    window = {&sheet, 200, 150, XWIN_NORMAL, true, true, false};
    ms_dec = {};
    g_ps2_mouse_buttons = g_usb_mouse_buttons = 0;
    g_desktop_left_pressed = g_desktop_left_dragged = g_desktop_context_menu_open = false;
    intercept_press = have_full_screen_app = false;
    resizes = caption_closes = caption_toggles = caption_minimizes = 0;
    wayland.clear();
}

static void report(int x, int y, uint8_t buttons, bool usb = false)
{
    mouse_x = x; mouse_y = y;
    mouse_update_button_source(usb ? &g_usb_mouse_buttons : &g_ps2_mouse_buttons, buttons);
    process_mouse_info();
}

int main()
{
    // An override-redirect menu can receive a complete Wayland click without
    // changing the editing window's keyboard focus or starting a resize.
    reset();
    SHEET editor = {};
    ms_dec.sht_now = &editor;
    window.type = XWIN_WAYLAND_POPUP;
    window.client_decorated = window.wayland_input = true;
    window.WinMPf = &window;
    sheet.type = NoEdgeWindowSheetType;
    report(101, 101, 1);
    assert(ms_dec.sht_now == &editor && !ms_dec.win_resize_lock && !ms_dec.win_move_lock);
    report(101, 101, 0);
    assert(ms_dec.sht_now == &editor && wayland.size() == 3);
    assert(wayland[0].type == MSG_WAYLAND_MOTION && wayland[0].high == 1 && wayland[0].low == 1);
    assert(wayland[1].type == MSG_WAYLAND_BUTTON && wayland[1].low);
    assert(wayland[2].type == MSG_WAYLAND_BUTTON && !wayland[2].low);

    // CSD content begins at the sheet origin. A drag delivers its release
    // past that sheet before hover leaves, without starting a native resize.
    reset();
    sheet.type = NoEdgeWindowSheetType;
    sheet.width = window.width;
    sheet.height = window.height;
    window.client_decorated = window.wayland_input = true;
    window.WinMPf = &window;
    report(181, 167, 1);
    assert(wayland.size() == 2 && wayland[0].type == MSG_WAYLAND_MOTION);
    assert(wayland[0].high == 81 && wayland[0].low == 67);
    assert(wayland[1].type == MSG_WAYLAND_BUTTON && wayland[1].high == 0x110 && wayland[1].low);
    report(80, 167, 1);
    assert(wayland.size() == 3 && wayland[2].type == MSG_WAYLAND_MOTION && wayland[2].high == -20);
    report(80, 167, 0);
    assert(wayland.size() == 5 && wayland[3].type == MSG_WAYLAND_BUTTON && !wayland[3].low);
    assert(wayland[4].type == MSG_WAYLAND_LEAVE && !ms_dec.win_resize_lock);
    intercept_press = true;
    report(181, 167, 1);
    assert(wayland.size() == 6 && wayland.back().type == MSG_WAYLAND_MOTION);
    report(181, 167, 0);
    assert(wayland.size() == 6);
    permission_dialog_active = true;
    send_wayland_pointer(181, 167, uint8_t{0}, 0, false, false);
    assert(wayland.size() == 7 && wayland.back().type == MSG_WAYLAND_LEAVE);
    permission_dialog_active = false;

    const int edges[][3] = {{100, 180, WindowResizeLeft}, {324, 180, WindowResizeRight},
                            {200, 100, WindowResizeTop}, {200, 297, WindowResizeBottom}};
    for (const auto &edge : edges)
    {
        for (bool desktop : {false, true})
        {
            reset();
            report(desktop ? 50 : 200, 180, 1);
            report(edge[0], edge[1], 1);
            report(edge[0], edge[1], 1); // A frame without movement cannot capture a held drag either.
            assert(!ms_dec.win_resize_lock && resizes == 0);
            assert(window.width == 200 && window.height == 150);
            report(edge[0], edge[1], 0);
            assert(!ms_dec.win_resize_lock && resizes == 0);
            report(edge[0], edge[1], 1);
            assert(ms_dec.win_resize_lock && ms_dec.resize_edges == edge[2]);
            report(edge[0] + 15, edge[1] + 10, 1);
            assert(ms_dec.win_resize_lock && ms_dec.resize_edges == edge[2] && resizes == 1);
            const unsigned resized = resizes;
            report(edge[0] + 20, edge[1] + 20, 0); // Release applies the final delta.
            assert(!ms_dec.left && !ms_dec.win_resize_lock && resizes > resized);
            assert(window.width == (edge[2] == WindowResizeLeft ? 180U :
                                    edge[2] == WindowResizeRight ? 220U : 200U));
            assert(window.height == (edge[2] == WindowResizeTop ? 130U :
                                     edge[2] == WindowResizeBottom ? 170U : 150U));
            report(sheet.bx, sheet.by + 80, 0);
            assert(!ms_dec.win_resize_lock);
        }
    }

    reset();
    report(200, 180, 1);
    report(324, 180, 1, true); // Pressing another device while left is held produces no new gesture.
    report(324, 180, 0);
    assert(ms_dec.left && !ms_dec.win_resize_lock);
    report(324, 180, 0, true);
    report(324, 180, 1, true);
    assert(ms_dec.win_resize_lock);

    reset();
    report(200, 180, 1);
    mouse_update_button_source(&g_ps2_mouse_buttons, 0);
    mouse_update_button_source(&g_ps2_mouse_buttons, 1);
    mouse_x = 324; mouse_y = 180;
    process_mouse_info(); // An up/down pair in one consumer pass is still a fresh press.
    assert(ms_dec.left && ms_dec.win_resize_lock);

    reset();
    intercept_press = true;
    report(324, 180, 1);
    intercept_press = false;
    report(324, 180, 1);
    assert(!ms_dec.win_resize_lock && resizes == 0);

    reset();
    report(150, 115, 1);
    assert(ms_dec.win_move_lock && !ms_dec.win_resize_lock);
    report(324, 180, 1);
    assert(ms_dec.win_move_lock && !ms_dec.win_resize_lock);

    for (bool wayland_input : {false, true})
    {
        reset();
        window.wayland_input = wayland_input;
        report(285, 113, 1);
        report(285, 113, 0);
        assert(caption_closes == 1 && caption_toggles == 0 && caption_minimizes == 0);

        reset();
        window.wayland_input = wayland_input;
        report(275, 113, 1);
        report(275, 113, 0);
        assert(caption_closes == 0 && caption_toggles == 1 && caption_minimizes == 0);

        reset();
        window.wayland_input = wayland_input;
        report(239, 113, 1);
        report(239, 113, 0);
        assert(caption_closes == 0 && caption_toggles == 0 && caption_minimizes == 1);
    }

    reset();
    window.wayland_input = window.client_decorated = true;
    sheet.type = NoEdgeWindowSheetType;
    sheet.width = window.width;
    sheet.height = window.height;
    report(285, 113, 1);
    report(285, 113, 0);
    assert(caption_closes == 0 && caption_toggles == 0 && caption_minimizes == 0);

    std::puts("Resize gestures: held drags, release/repress, all edges, final delta, merged devices, overlays, titlebar PASS");
}
"""


class WindowResizeInputTests(unittest.TestCase):
    def test_resize_requires_a_fresh_left_press(self):
        source = (ROOT / "driver/ps2/mouse.cpp").read_text()
        header = (ROOT / "include/ps2/mouse.h").read_text()
        state = re.search(r"typedef struct\s*\{[\s\S]*?\}\s*mouse_dec;", header)[0]
        enums = "\n".join(re.findall(r"enum (?:WindowResizeEdge|MouseCursorShape)\s*\{[\s\S]*?\};", source))
        hit_types = source[source.index("enum class MouseHitKind"):source.index("static MouseHit mouse_hit_test(")]
        constants = "\n".join(re.findall(
            r"^static const (?:int|uint32_t|uint64_t) WINDOW_(?:RESIZE_HOTZONE|TOP_RESIZE_INSET|DRAG_THRESHOLD|"
            r"MIN_CONTENT_WIDTH|MIN_CONTENT_HEIGHT|RESIZE_FRAME_INTERVAL_NS) = .*?;", source, re.M))
        frame = function_source((ROOT / "include/graphics/window/window.h").read_text(),
                                "static inline bool window_has_server_frame(")
        functions = [frame] + [function_source(source, signature) for signature in (
            "static void mouse_update_button_source(", "static bool apply_pending_window_resize(",
            "static uint8_t get_window_resize_edges(", "static WINDOWLS *find_resize_window_at(",
            "static bool is_point_in_window(", "static MouseHit mouse_hit_test(",
            "static bool desktop_mouse_area_at(", "static void send_wayland_pointer(",
            "static bool begin_window_resize_drag(",
            "static bool activate_window_at(", "static bool process_left_button_down(",
            "static void reset_titlebar_click(", "static void send_pointer_message(",
            "static bool send_window_mouse_message(", "static void process_left_button_press(",
            "static void process_window_resize_drag(", "static void send_window_left_release(",
            "void process_mouse_button()", "void process_mouse_info()")]
        with tempfile.TemporaryDirectory(prefix="xj380-window-resize-") as directory:
            work = Path(directory)
            harness = work / "resize.cpp"
            harness.write_text("\n".join([PREFIX, state, enums, hit_types, constants, ADAPTERS, *functions, HARNESS]))
            executable = work / "resize"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g",
                            "-fno-pie", "-no-pie", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-I", str(ROOT / "tests"), str(harness), "-o", str(executable)], check=True, timeout=60)
            subprocess.run([str(executable)], check=True, timeout=20, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
