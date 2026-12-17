"""Check desktop drag publication and rendering work at every paint boundary."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_desktop_clicks import function


ROOT = Path(__file__).resolve().parents[1]

PREFIX = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
using HDLE = uint64_t;
using UINT64 = uint64_t;
using INT64 = int64_t;
using UINT8 = uint8_t;
struct XCOLOR { uint8_t Red, Green, Blue; };
struct XCOLORA { uint8_t Red, Green, Blue, Alpha; };
struct XTextRect { int x, y, width, height; };
struct DesktopIconFrame {
    int hovered_icon, hovered_slot, selected_icon, selected_slot;
    int drag_icon, origin_slot, preview_slot, drag_x, drag_y;
};
static HDLE g_desktop_handle = 1, g_desktop_surface;
static UINT64 g_screen_width = 440, g_screen_height = 360;
static const int ICON_CELL_W = 110, ICON_CELL_H = 110;
static int g_icon_count = 3, g_icon_slots[3] = {0, 1, 4};
static int g_hovered_icon = -1, g_selected_icon = -1, g_drag_icon = -1;
static int g_drag_origin_slot, g_drag_preview_slot, g_drag_offset_x, g_drag_offset_y;
static bool g_dragging_icon, g_icon_drag_moved, g_needs_redraw;
static XCOLORA *g_background_pixels, *g_static_desktop_pixels;
static bool g_wallpaper_checkpoint, g_static_checkpoint, g_launch_in_progress;
static int g_static_drag_icon = -2;
static XTextRect g_feedback_rects[3];
static unsigned g_feedback_rect_count;
static bool g_context_menu_open;
static int g_widget_area_x1, g_widget_area_y1, g_widget_area_x2, g_widget_area_y2;
static UINT64 g_shortcut_error_deadline;
static bool begin_failed, commit_failed, active, full_damage;
static unsigned full_writes, partial_refreshes, commits, icon_draws[3];
static XTextRect damage;
static std::vector<XCOLORA> visible(440 * 360), surface, committed, wallpaper(440 * 360);
static int icon_x(int slot) { return 20 + slot / 2 * 110; }
static int icon_y(int slot) { return 30 + slot % 2 * 110; }
static void assert_unpublished()
{
    assert(active);
    assert(visible.size() == committed.size());
    assert(!memcmp(visible.data(), committed.data(), visible.size() * sizeof(XCOLORA)));
}
static INT64 xapi_BeginPaint(HDLE window, UINT64 width, UINT64 height)
{
    assert(window == 1 && width == 440 && height == 360 && !active);
    if (begin_failed) return -12;
    active = true;
    full_damage = false;
    damage = {};
    committed = visible;
    surface = visible;
    return 77;
}
static INT64 xapi_EndPaint(HDLE window, HDLE drawing)
{
    assert(window == 1 && drawing == 77);
    assert_unpublished();
    active = false;
    if (commit_failed) return -11;
    if (full_damage) visible = surface;
    else for (int y = damage.y; y < damage.y + damage.height; ++y)
        memcpy(visible.data() + y * 440 + damage.x, surface.data() + y * 440 + damage.x,
               damage.width * sizeof(XCOLORA));
    ++commits;
    return 0;
}
static void xapi_CancelPaint(HDLE window, HDLE drawing)
{
    assert(window == 1 && drawing == 77);
    assert_unpublished();
    active = false;
}
static INT64 xapi_SavePaintCheckpoint(HDLE, HDLE) { return -1; }
static INT64 xapi_RestorePaintCheckpoint(HDLE, HDLE, int, int, int, int) { return -1; }
static INT64 xapi_RestorePaintWallpaper(HDLE, HDLE, int, int, int, int, bool) { return -1; }
static INT64 xapi_PaintBitmapOver(HDLE, HDLE, int, int, int, int, const XCOLORA *) { return -1; }
static void xapi_ReadBufferA(HDLE drawing, int x, int y, int width, int height, XCOLOR *output)
{
    assert(drawing == 77);
    assert_unpublished();
    assert(x >= 0 && y >= 0 && x + width <= 440 && y + height <= 360);
    XCOLORA *pixels = (XCOLORA *)output;
    for (int row = 0; row < height; ++row)
        memcpy(pixels + row * width, surface.data() + (y + row) * 440 + x, width * sizeof(XCOLORA));
}
static void xapi_WriteBufferA(HDLE drawing, int x, int y, int width, int height, const XCOLORA *pixels)
{
    assert(drawing == 77);
    assert_unpublished();
    assert(x >= 0 && y >= 0 && x + width <= 440 && y + height <= 360);
    if (width == 440 && height == 360) ++full_writes;
    for (int row = 0; row < height; ++row)
        memcpy(surface.data() + (y + row) * 440 + x, pixels + row * width, width * sizeof(XCOLORA));
}
static void xapi_RefreshWindow(HDLE drawing)
{
    assert(drawing == 77);
    assert_unpublished();
    full_damage = true;
}
static void xapi_RefreshPartWindow(HDLE drawing, int x1, int y1, int x2, int y2)
{
    assert(drawing == 77);
    assert_unpublished();
    ++partial_refreshes;
    x2 = std::min(x2, 440); y2 = std::min(y2, 360);
    if (damage.width) {
        x2 = std::max(x2, damage.x + damage.width); y2 = std::max(y2, damage.y + damage.height);
        x1 = std::min(x1, damage.x); y1 = std::min(y1, damage.y);
    }
    damage = {x1, y1, x2 - x1, y2 - y1};
}
static void draw_background(const char *) { assert(false); }
static const char *g_desktop_background_path = "unused";
static bool desktop_widgets_visible() { return false; }
static void draw_desktop_widgets() { assert_unpublished(); }
static void draw_shortcut_error() { assert_unpublished(); }
static void draw_context_menu()
{
    assert_unpublished();
    if (!g_context_menu_open) return;
    const XCOLORA pixels[] = {{246, 251, 255, 255}, {246, 251, 255, 255}};
    xapi_WriteBufferA(g_desktop_surface, 200, 150, 2, 1, pixels);
}
static void draw_desktop_icon_at(int icon, int slot, int offset_x = 0, int offset_y = 0)
{
    assert_unpublished();
    assert(icon >= 0 && icon < 3);
    ++icon_draws[icon];
    XCOLORA pixels[64];
    for (XCOLORA &pixel : pixels) pixel = {(uint8_t)(100 + icon * 30), 20, 180, 255};
    xapi_WriteBufferA(g_desktop_surface, icon_x(slot) + 30 + offset_x, icon_y(slot) + 30 + offset_y, 8, 8, pixels);
}
'''

MAIN = r'''
int main()
{
    for (XCOLORA &pixel : wallpaper) pixel = {10, 40, 70, 255};
    visible = wallpaper;
    g_background_pixels = wallpaper.data();
    assert(begin_desktop_paint());
    draw_static_desktop(capture_icon_frame());
    xapi_RefreshWindow(g_desktop_surface);
    XTextRect rects[3];
    finish_desktop_paint(rects, 0, true);
    assert(commits == 1 && g_static_drag_icon == -1);
    std::vector<XCOLORA> baseline = visible;

    g_drag_icon = g_selected_icon = 0;
    g_dragging_icon = g_icon_drag_moved = true;
    g_drag_origin_slot = g_drag_preview_slot = 0;
    g_drag_offset_x = 8;
    repaint_desktop_icons(false);
    assert(g_static_drag_icon == 0 && g_feedback_rect_count == 2);
    unsigned other1 = icon_draws[1], other2 = icon_draws[2], writes = full_writes;
    for (int step = 9; step < 30; ++step) {
        g_drag_offset_x = step;
        repaint_desktop_icons(false);
        assert(icon_draws[1] == other1 && icon_draws[2] == other2);
        assert(full_writes == writes && !full_damage);
        assert(visible[170 * 440 + 50].Red == baseline[170 * 440 + 50].Red);
        assert(!memcmp(visible.data() + 60 * 440 + 270, baseline.data() + 60 * 440 + 270,
                       8 * sizeof(XCOLORA)));
    }
    assert(partial_refreshes > 0);
    assert(visible[30 * 440 + 20].Blue == 255); // Strong target at the original cell.
    assert(visible[60 * 440 + 79].Red == 100); // Icon follows all 29 pixels of movement.

    g_drag_preview_slot = 1;
    g_drag_offset_y = 110;
    repaint_desktop_icons(false);
    assert(icon_draws[1] == other1 + 1 && icon_draws[2] == other2); // Only the occupied target redraws.
    g_icon_slots[0] = 1; g_icon_slots[1] = 0;
    g_dragging_icon = g_icon_drag_moved = false;
    g_drag_icon = -1;
    repaint_desktop_icons(false);
    assert(g_static_drag_icon == -1 && g_feedback_rect_count == 1);
    assert(visible[140 * 440 + 20].Blue == 255); // Selection follows the drop.
    assert(visible[60 * 440 + 50].Red == 130); // Displaced icon returned to the source slot.

    const auto before_menu = visible;
    g_launch_in_progress = true;
    g_context_menu_open = true;
    repaint_desktop_icons(true);
    assert(visible[150 * 440 + 200].Red == 246);
    g_context_menu_open = false;
    repaint_desktop_icons(true);
    assert(!memcmp(visible.data(), before_menu.data(), visible.size() * sizeof(XCOLORA)));
    g_launch_in_progress = false;

    std::vector<XCOLORA> before_failure = visible;
    begin_failed = true;
    repaint_desktop_icons(false);
    assert(g_needs_redraw && !active && !memcmp(visible.data(), before_failure.data(), visible.size() * 4));
    begin_failed = false; commit_failed = true; g_needs_redraw = false;
    g_hovered_icon = 2;
    repaint_desktop_icons(false);
    assert(g_needs_redraw && !g_desktop_surface && g_static_drag_icon == -2);
    assert(!memcmp(visible.data(), before_failure.data(), visible.size() * 4));
    free(g_static_desktop_pixels);
}
'''


class DesktopPaintTests(unittest.TestCase):
    def test_drag_updates_publish_atomically_without_redrawing_unrelated_icons(self):
        compiler = shutil.which("g++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "user/desktop/desktop.cpp").read_text()
        selected = (
            "static HDLE desktop_draw_handle()",
            "static bool begin_desktop_paint()",
            "static void finish_desktop_paint(",
            "static XCOLORA icon_tint_pixel(",
            "static const XCOLORA *icon_tint_bitmap(",
            "static bool draw_icon_selection_box(",
            "static DesktopIconFrame capture_icon_frame()",
            "static XTextRect icon_cell_rect(",
            "static unsigned icon_feedback_rects(",
            "static bool restore_static_desktop_rect(",
            "static void draw_desktop_icons(",
            "static bool draw_icon_feedback(",
            "static void cache_static_desktop(",
            "static void draw_static_desktop(",
            "static bool feedback_intersects(",
            "static bool draw_desktop_feedback(",
            "static void repaint_desktop_icons(",
        )
        with tempfile.TemporaryDirectory(prefix="xj380-desktop-paint-") as directory:
            harness = Path(directory) / "desktop_paint.cpp"
            harness.write_text(PREFIX + "\n\n".join(function(source, name) for name in selected) + MAIN)
            binary = Path(directory) / "desktop-paint"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-omit-frame-pointer", "-g", str(harness), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
