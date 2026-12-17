"""Exercise desktop click/drag handlers with slow settings I/O and a fake clock."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


PREFIX = r"""
#include <cassert>
#include <cstdint>
#include <ctime>
#include "include/user/settings.h"
#include "include/xpointer.h"
using UINT64 = uint64_t;
enum { MSG_LBUTTON, MSG_RBUTTON, MSG_CRL, MSG_LBUTTON_PRESS, MSG_MOVE };
static int g_last_click_icon = -1;
static UINT64 g_last_click_ns, g_double_click_ns;
static bool g_needs_redraw, g_icons_dirty, g_overlays_dirty, g_context_menu_open, g_dragging_icon, g_icon_drag_moved;
static int g_hovered_icon = -1, g_selected_icon = -1, g_pointer_x = -1, g_pointer_y = -1;
static int g_drag_icon = -1, g_drag_start_x, g_drag_start_y, g_drag_origin_slot, g_drag_preview_slot;
static int g_drag_offset_x, g_drag_offset_y;
static int g_icon_count = 2, g_icon_slots[2] = {0, 1}, g_context_menu_x, g_context_menu_y;
static const int ICON_DRAG_THRESHOLD = 5;
static UINT64 now_ns = 1000000000ULL, configured_timeout = 500;
static unsigned launches, settings_reads, layout_saves;
static bool clock_failed;
static UINT64 xj380_read_setting_number(const char *, UINT64)
{
    ++settings_reads;
    // A disk read can exceed the double-click interval. It belongs outside
    // the input callback, which must remain responsive to the second click.
    now_ns += 750000000ULL;
    return configured_timeout;
}
static int test_clock_gettime(int, timespec *now)
{
    if (clock_failed) return -1;
    now->tv_sec = now_ns / 1000000000ULL;
    now->tv_nsec = now_ns % 1000000000ULL;
    return 0;
}
#define clock_gettime test_clock_gettime
static int icon_at(int x, int y)
{
    if (x < 0 || x >= 110 || y < 24 || y >= 244) return -1;
    int slot = (y - 24) / 110;
    for (int i = 0; i < g_icon_count; ++i) if (g_icon_slots[i] == slot) return i;
    return -1;
}
static void open_desktop_icon_at(int, int) { ++launches; }
static int nearest_icon_slot(int, int y) { return (y - 24) / 110; }
static void save_icon_layout() { ++layout_saves; }
static bool handle_context_menu_click(int, int)
{
    bool open = g_context_menu_open;
    g_context_menu_open = false;
    return open;
}
static bool open_widget_app_at(int, int) { return false; }
static void handle_widget_command(UINT64) {}
static void remember_context_shortcut(int, int) {}
"""


MAIN = r"""
static void click(int x = 55, int y = 65)
{
    desktop_MessagePrcor(MSG_LBUTTON_PRESS, x, y);
    now_ns += 30000000ULL;
    desktop_MessagePrcor(MSG_LBUTTON, x, y);
}

static void timed_click(UINT64 captured_ns, int x = 55, int y = 65)
{
    static UINT64 sequence;
    desktop_MessagePrcor(xpointer_message_type(MSG_LBUTTON_PRESS, ++sequence), captured_ns,
                        xpointer_message_position(x, y));
    desktop_MessagePrcor(xpointer_message_type(MSG_LBUTTON, ++sequence), captured_ns + 30000000ULL,
                        xpointer_message_position(x, y));
}

static void reset()
{
    reset_desktop_double_click();
    g_needs_redraw = g_icons_dirty = g_overlays_dirty = false;
    g_context_menu_open = false;
    g_hovered_icon = g_selected_icon = -1;
    launches = layout_saves = 0;
    now_ns += 3000000000ULL;
}

int main()
{
    load_mouse_settings();
    assert(settings_reads == 1 && g_double_click_ns == 500000000ULL);
    reset();
    desktop_MessagePrcor(MSG_MOVE, 55, 65);
    assert(g_hovered_icon == 0 && g_selected_icon == -1 && g_icons_dirty && !g_needs_redraw);
    g_icons_dirty = false;
    desktop_MessagePrcor(MSG_MOVE, 56, 66);
    assert(!g_icons_dirty); // Moving within the same hovered cell needs no repaint.
    desktop_MessagePrcor(MSG_MOVE, 55, 175);
    assert(g_hovered_icon == 1 && g_icons_dirty);
    desktop_MessagePrcor(MSG_MOVE, (UINT64)-1, (UINT64)-1);
    assert(g_hovered_icon == -1 && g_selected_icon == -1);
    click();
    assert(launches == 0 && !g_needs_redraw && layout_saves == 0 && g_selected_icon == 0 && g_icons_dirty);
    desktop_MessagePrcor(MSG_MOVE, 55, 175);
    assert(g_hovered_icon == 1 && g_selected_icon == 0); // Hover never replaces selection.
    now_ns += 120000000ULL;
    click();
    assert(launches == 1 && !g_needs_redraw && settings_reads == 1 && g_selected_icon == 0);
    now_ns += 120000000ULL;
    click();
    assert(launches == 1); // A third click starts a fresh pair.
    reset();
    click();
    now_ns += 600000000ULL;
    click();
    assert(launches == 0);
    reset();
    click();
    click(55, 175);
    assert(launches == 0); // Different icons never form a double click.
    reset();
    click();
    desktop_MessagePrcor(MSG_RBUTTON, 400, 300);
    assert(g_overlays_dirty && !g_needs_redraw); // Menus repaint without a wallpaper read.
    click();
    click();
    assert(launches == 0); // Opening/dismissing a context menu resets the pair.
    reset();
    click();
    clock_failed = true;
    click();
    clock_failed = false;
    click();
    assert(launches == 0);
    reset();
    desktop_MessagePrcor(MSG_LBUTTON_PRESS, 55, 65);
    assert(g_selected_icon == 0 && g_icons_dirty); // Strong feedback starts on press.
    g_icons_dirty = false;
    desktop_MessagePrcor(MSG_MOVE, 59, 69);
    assert(!g_icon_drag_moved && layout_saves == 0);
    desktop_MessagePrcor(MSG_MOVE, 62, 65);
    assert(g_icon_drag_moved && g_drag_preview_slot == 0 && g_drag_offset_x == 7 && g_drag_offset_y == 0);
    g_icons_dirty = false;
    desktop_MessagePrcor(MSG_MOVE, 63, 66);
    assert(g_icons_dirty && g_drag_offset_x == 8 && g_drag_offset_y == 1);
    desktop_MessagePrcor(MSG_LBUTTON, 63, 66);
    assert(g_selected_icon == 0 && !g_dragging_icon && layout_saves == 1 && !g_needs_redraw);
    reset();
    desktop_MessagePrcor(MSG_LBUTTON_PRESS, 55, 65);
    desktop_MessagePrcor(MSG_MOVE, 55, 175);
    desktop_MessagePrcor(MSG_LBUTTON, 55, 175);
    assert(layout_saves == 1 && g_icons_dirty && !g_needs_redraw && launches == 0);
    assert(g_icon_slots[0] == 1 && g_icon_slots[1] == 0);
    assert(g_selected_icon == 0 && g_hovered_icon == 0);
    assert(!g_dragging_icon && !g_icon_drag_moved && g_drag_icon == -1);
    reset();
    click();
    // The release can be the first report past the drag threshold.
    desktop_MessagePrcor(MSG_LBUTTON_PRESS, 55, 175);
    desktop_MessagePrcor(MSG_LBUTTON, 55, 65);
    assert(layout_saves == 1 && g_icons_dirty && !g_needs_redraw && launches == 0);
    reset();
    click();
    assert(!g_needs_redraw && layout_saves == 0);
    click(400, 300);
    assert(g_selected_icon == -1 && g_hovered_icon == -1 && launches == 0);
    reset();
    configured_timeout = 1;
    load_mouse_settings();
    assert(g_double_click_ns == XJ380_MOUSE_DOUBLE_CLICK_MIN_MS * 1000000ULL);
    configured_timeout = 99999;
    load_mouse_settings();
    assert(g_double_click_ns == XJ380_MOUSE_DOUBLE_CLICK_MAX_MS * 1000000ULL);
    configured_timeout = 900;
    load_mouse_settings();
    reset();
    click();
    now_ns += 700000000ULL;
    click();
    assert(launches == 1); // Updated user preferences still take effect.

    configured_timeout = XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS;
    load_mouse_settings();
    assert(g_double_click_ns == 1000000000ULL);
    const UINT64 intervals[] = {900000000ULL, 999999999ULL, 1000000000ULL, 1000000001ULL};
    for (UINT64 interval : intervals)
    {
        reset();
        click();
        now_ns += interval - 30000000ULL; // click() advances another 30ms before release.
        click();
        assert(launches == (interval < 1000000000ULL ? 1U : 0U));
    }

    // The callback clock can fail or jump while captured input remains valid.
    reset(); clock_failed = true;
    timed_click(0); now_ns += 3000000000ULL; timed_click(150000000ULL);
    assert(launches == 1);
    timed_click(300000000ULL); assert(launches == 1);
    reset();
    timed_click(1000000000ULL); timed_click(2200000000ULL); assert(launches == 0);
    timed_click(2350000000ULL); assert(launches == 1);
    reset();
    timed_click(1000000000ULL);
    desktop_MessagePrcor(xpointer_message_type(MSG_POINTER_CANCEL, 99), 1100000000ULL, 0);
    timed_click(1150000000ULL); assert(launches == 0);
    timed_click(1300000000ULL); assert(launches == 1);
    clock_failed = false;
}
"""


class DesktopClickTests(unittest.TestCase):
    def test_pointer_routing_clears_hover_and_preserves_drag_capture(self):
        compiler = shutil.which("g++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "driver/ps2/mouse.cpp").read_text()
        prefix = r'''
#include <cassert>
#include <cstdint>
static const int MSG_MOVE = 1;
static struct { bool left; } ms_dec;
static bool g_desktop_left_pressed, g_desktop_left_dragged, g_desktop_hovered, desktop_visible;
static int g_desktop_press_x = 55, g_desktop_press_y = 65;
static unsigned moves;
static uint64_t last_x, last_y;
static int abs_int(int value) { return value < 0 ? -value : value; }
static bool desktop_mouse_area_at(int, int) { return desktop_visible; }
static bool send_desktop_mouse_message(uint64_t type, uint64_t x, uint64_t y)
{
    assert(type == MSG_MOVE);
    ++moves; last_x = x; last_y = y;
    return true;
}
'''
        main = r'''
int main() {
    send_desktop_pointer_move(55, 65);
    assert(moves == 0);
    desktop_visible = true;
    send_desktop_pointer_move(55, 65);
    assert(moves == 1 && last_x == 55 && last_y == 65 && g_desktop_hovered);
    desktop_visible = false;
    send_desktop_pointer_move(90, 90);
    assert(moves == 2 && last_x == (uint64_t)-1 && last_y == (uint64_t)-1 && !g_desktop_hovered);
    send_desktop_pointer_move(95, 95);
    assert(moves == 2); // No repeated leave events over another window.
    ms_dec.left = g_desktop_left_pressed = true;
    send_desktop_pointer_move(56, 66);
    assert(moves == 3 && !g_desktop_left_dragged);
    send_desktop_pointer_move(90, 90);
    assert(moves == 4 && last_x == 90 && last_y == 90 && g_desktop_left_dragged);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-desktop-pointer-") as directory:
            harness = Path(directory) / "pointer.cpp"
            harness.write_text(prefix + function(source, "static void send_desktop_pointer_move(") + main)
            binary = Path(directory) / "pointer"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", str(harness),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_highlights_blend_with_wallpaper_and_clip_at_screen_edges(self):
        compiler = shutil.which("g++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "user/desktop/desktop.cpp").read_text()
        prefix = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
using UINT64 = uint64_t;
using UINT8 = uint8_t;
struct XCOLOR { uint8_t Red, Green, Blue; };
struct XCOLORA { uint8_t Red, Green, Blue, Alpha; };
static const int ICON_CELL_W = 4, ICON_CELL_H = 4;
static const UINT64 g_desktop_handle = 1, g_screen_width = 10, g_screen_height = 6;
static UINT64 desktop_draw_handle() { return g_desktop_handle; }
static XCOLORA screen[60];
static XCOLORA *g_background_pixels;
static bool g_wallpaper_checkpoint, g_static_checkpoint;
static int xapi_RestorePaintWallpaper(UINT64, UINT64, int, int, int, int, bool) { return -1; }
static int xapi_PaintBitmapOver(UINT64, UINT64, int, int, int, int, const XCOLORA *) { return -1; }
static int icon_x(int slot) { return 1 + 4 * slot; }
static int icon_y(int) { return 1; }
static void xapi_ReadBufferA(UINT64, int x, int y, int width, int height, XCOLOR *output)
{
    XCOLORA *pixels = (XCOLORA *)output;
    assert(x >= 0 && y >= 0 && x + width <= 10 && y + height <= 6);
    for (int row = 0; row < height; ++row)
        for (int column = 0; column < width; ++column)
            pixels[row * width + column] = screen[(y + row) * 10 + x + column];
}
static void xapi_WriteBufferA(UINT64, int x, int y, int width, int height, XCOLORA *pixels)
{
    for (int row = 0; row < height; ++row)
        for (int column = 0; column < width; ++column)
            screen[(y + row) * 10 + x + column] = pixels[row * width + column];
}
static void reset_screen() { for (XCOLORA &pixel : screen) pixel = {100, 80, 60, 255}; }
'''
        main = r'''
int main() {
    reset_screen();
    draw_icon_selection_box(0, false);
    XCOLORA weak = screen[22], weak_border = screen[11];
    assert(weak.Blue > 60 && weak.Blue < 100 && weak.Alpha == 255);
    assert(weak_border.Blue > weak.Blue && weak_border.Blue < 255);
    assert(screen[0].Red == 100 && screen[0].Blue == 60);
    reset_screen();
    draw_icon_selection_box(0, true);
    assert(screen[22].Blue > weak.Blue && screen[22].Alpha == 255);
    assert(screen[11].Red == 159 && screen[11].Green == 210 && screen[11].Blue == 255);
    draw_icon_selection_box(2, false); // Right edge clips to a single column.
    draw_icon_selection_box(3, false); // Entirely outside: no buffer access.
    assert(screen[59].Blue == 60);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-desktop-highlight-") as directory:
            harness = Path(directory) / "highlight.cpp"
            selected = ("static XCOLORA icon_tint_pixel(", "static const XCOLORA *icon_tint_bitmap(",
                        "static bool draw_icon_selection_box(")
            harness.write_text(prefix + "\n".join(function(source, name) for name in selected) + main)
            binary = Path(directory) / "highlight"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", str(harness),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_new_shortcuts_preserve_existing_icon_positions(self):
        compiler = shutil.which("g++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "user/desktop/desktop.cpp").read_text()
        prefix = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
using UINT32 = uint32_t;
static const int MAX_DESKTOP_ICONS = 8;
struct DesktopIconPosition { char name[256]; int slot; };
static struct { UINT32 count; DesktopIconPosition positions[8]; } g_icon_settings;
static int g_icon_slots[8], g_icon_count = 4;
static const char *keys[8] = {":system:", ":trash:", "new.jlo", "existing.jlo"};
static const char *desktop_icon_key(int index) { return keys[index]; }
static int desktop_slot_count() { return 8; }
static void copy_cstr(char *out, size_t size, const char *text) { strncpy(out, text, size - 1); out[size - 1] = 0; }
'''
        selected = ("static int saved_icon_slot(", "static void set_saved_icon_slot(const char *key, int slot)\n{",
                    "static bool icon_slot_used_before(", "static void arrange_icon_slots()")
        main = r'''
int main() {
    set_saved_icon_slot("existing.jlo", 2);
    arrange_icon_slots();
    assert(g_icon_slots[0] == 0 && g_icon_slots[1] == 1);
    assert(g_icon_slots[3] == 2 && g_icon_slots[2] == 3);
    keys[2] = "newer.jlo"; keys[4] = "new.jlo"; g_icon_count = 5;
    arrange_icon_slots();
    assert(g_icon_slots[3] == 2 && g_icon_slots[4] == 3 && g_icon_slots[2] == 4);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-desktop-layout-") as directory:
            harness = Path(directory) / "layout.cpp"
            harness.write_text(prefix + "\n".join(function(source, name) for name in selected) + main)
            binary = Path(directory) / "layout"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", str(harness),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_hover_selection_double_clicks_and_dragging_use_lightweight_feedback(self):
        compiler = shutil.which("g++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "user/desktop/desktop.cpp").read_text()
        selected = (
            "static void load_mouse_settings()",
            "static void reset_desktop_double_click()",
            "static void open_desktop_icon_on_double_click(",
            "static void update_icon_hover(",
            "static void select_desktop_icon(",
            "static void begin_icon_drag(",
            "static void move_icon_drag(",
            "static bool end_icon_drag(",
            "static void desktop_MessagePrcor(",
        )
        with tempfile.TemporaryDirectory(prefix="xj380-desktop-clicks-") as directory:
            tmp = Path(directory)
            harness = tmp / "desktop_clicks.cpp"
            harness.write_text(PREFIX + "\n\n".join(function(source, name) for name in selected) + MAIN)
            binary = tmp / "desktop-clicks"
            subprocess.run(
                [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT),
                 str(harness), "-o", str(binary)], check=True,
            )
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
