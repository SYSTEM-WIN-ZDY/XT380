"""Render the real demo bars through XAPI's drawing and dirty-region code."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def section(path, begin, end):
    text = (ROOT / path).read_text()
    offset = text.index(begin)
    return text[offset:text.index(end, offset)]


class AnimationDemoTests(unittest.TestCase):
    def test_intermediate_frames_bounds_and_replay(self):
        compiler = shutil.which("c++")
        if compiler is None:
            self.skipTest("A host C++ compiler is required")
        source = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
using UINT32 = uint32_t;
using HDLE = uint64_t;
struct SHEET_BUFFER { uint8_t r, g, b, a; };
struct SHEET { uint32_t width, height; int bx, by; void *buffer; };
struct SHEET_INFO { uint32_t scrx, scry; };
struct WINDOWLS { int type; SHEET *w_sheet; };
struct WINDOW_HANDLE {
    WINDOWLS *WindowNodePtr;
    bool dirty;
    int dirty_x1, dirty_y1, dirty_x2, dirty_y2;
    bool is_paint_surface = false;
};
constexpr int XWIN_NORMAL = 0;
constexpr int XWIN_DOCK = 1;
struct TextControlGuard { TextControlGuard() {} ~TextControlGuard() {} };
static unsigned dock_invalidations;
static void flush_task_dock() { ++dock_invalidations; }
constexpr int screen_width = 800, screen_height = 480;
constexpr int sheet_width = 444, sheet_height = 237;
constexpr uint32_t untouched = 0x12345678;
static uint32_t canvas[sheet_width * sheet_height];
static uint32_t screen[screen_width * screen_height];
static SHEET_INFO info{screen_width, screen_height};
static SHEET_INFO *sht_img = &info;
static SHEET sheet{sheet_width, sheet_height, 89, 63, canvas};
static WINDOWLS window{XWIN_NORMAL, &sheet};
static WINDOW_HANDLE window_handle{&window, false, 0, 0, 0, 0};
static HDLE demo_window = 1;
static int refresh_count, last_x1, last_y1, last_x2, last_y2;
static uint64_t get_physical_memory_offset() { return 0; }
static WINDOW_HANDLE *xapi_get_window_handle(uint64_t handle)
{ return handle == demo_window ? &window_handle : nullptr; }
static SHEET *xapi_get_window_sheet(WINDOW_HANDLE *handle)
{ return handle->WindowNodePtr->w_sheet; }
static SHEET *xapi_find_window_sheet(WINDOW_HANDLE *handle)
{ return xapi_get_window_sheet(handle); }
static int window_gpu_materialize(WINDOWLS *) { return 0; }
static int getBX(SHEET_INFO *, SHEET *value) { return value->bx; }
static int getBY(SHEET_INFO *, SHEET *value) { return value->by; }
static int getXsize(SHEET_INFO *, SHEET *value) { return value->width; }
static int getYsize(SHEET_INFO *, SHEET *value) { return value->height; }
static bool redraw_text_input_box_components(SHEET *) { return true; }
static bool window_paint_is_handle(uint64_t) { return false; }
static WINDOW_HANDLE *window_paint_resolve_deferred(uint64_t) { return nullptr; }
static bool window_paint_fills(WINDOW_HANDLE *, const G2DRect *, uint32_t, G2DColor) { return false; }
enum class WindowDrawResult { Fallback, Published, Stale };
static constexpr uint32_t max_live_paint_ops = 4;
static WindowDrawResult window_paint_live_draw(WINDOW_HANDLE *, const G2DOperation *, uint32_t)
{
    return WindowDrawResult::Fallback;
}
static bool window_paint_flush(WINDOW_HANDLE *) { return true; }
static bool window_paint_refresh(WINDOW_HANDLE *, int, int, int, int) { return false; }
// Present only the submitted damage, so drawing outside it remains invisible.
static void refresh_part_sheet(SHEET_INFO *, int x1, int y1, int x2, int y2)
{
    assert(x1 >= sheet.bx && y1 >= sheet.by);
    assert(x2 <= sheet.bx + (int)sheet.width && y2 <= sheet.by + (int)sheet.height);
    assert(x1 < x2 && y1 < y2);
    ++refresh_count;
    last_x1 = x1; last_y1 = y1; last_x2 = x2; last_y2 = y2;
    for (int y = y1; y < y2; ++y)
        memcpy(screen + y * screen_width + x1,
               canvas + (y - sheet.by) * sheet_width + x1 - sheet.bx,
               (x2 - x1) * sizeof(uint32_t));
}
PRODUCTION_GUI
static void xapi_DrawRect(HDLE handle, UINT32 x1, UINT32 y1, UINT32 x2, UINT32 y2,
                          UINT32 color, bool fill)
{
    assert(fill);
    assert(do_xapi_DrawRect_fill(handle, x1, y1, x2, y2, color));
}
static void xapi_RefreshWindow(HDLE handle) { assert(do_xapi_RefreshWindow(handle)); }
static void xapi_RefreshPartWindow(HDLE handle, UINT32 x1, UINT32 y1, UINT32 x2, UINT32 y2)
{ assert(do_xapi_RefreshPartWindow(handle, x1, y1, x2, y2)); }
PRODUCTION_DEMO
static uint32_t packed_color(uint32_t rgba)
{ return (rgba >> 24) | ((rgba >> 8) & 0x0000ff00) | ((rgba << 8) & 0x00ff0000) | (rgba << 24); }
static uint32_t expected_bar_pixel(int x, int y, int linear, int ease_out)
{
    if (x < 20 || x >= 320) return untouched;
    int value;
    uint32_t color;
    if (y >= 48 && y < 72) { value = linear; color = 0x4080ffff; }
    else if (y >= 108 && y < 132) { value = ease_out; color = 0x30b080ff; }
    else return untouched;
    value = std::max(0, std::min(300, value));
    return packed_color(x - 20 < value ? color : 0xe8e8e8ff);
}
static void check_pixels(int linear, int ease_out, bool check_outside)
{
    for (int y = 0; y < screen_height; ++y)
        for (int x = 0; x < screen_width; ++x) {
            uint32_t expected = expected_bar_pixel(x - sheet.bx - 12, y - sheet.by - 27,
                                                    linear, ease_out);
            if (!check_outside && expected == untouched) continue;
            if (screen[y * screen_width + x] != expected) {
                fprintf(stderr, "values=(%d,%d), screen=(%d,%d): got %08x, expected %08x\n",
                        linear, ease_out, x, y, screen[y * screen_width + x], expected);
                assert(false && "Progress bar pixels were not presented within their correct bounds");
            }
        }
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    bool bounds = strcmp(argv[1], "bounds") == 0;
    // Exercise a normal window both at its initial position and after movement.
    for (int position = 0; position < 2; ++position) {
        sheet.bx = position ? 211 : 89;
        sheet.by = position ? 147 : 63;
        window_handle.dirty = false;
        std::fill_n(canvas, sheet_width * sheet_height, untouched);
        std::fill_n(screen, screen_width * screen_height, untouched);
        // Initial full submission mirrors paint_labels() at application startup.
        paint_values(0, 0);
        xapi_RefreshWindow(demo_window);
        const int frames[][2] = {{1, 3}, {75, 173}, {155, 268}, {299, 299}, {300, 300},
                                 {0, 0}, {92, 211}, {-10, 500}};
        for (const auto &values : frames) {
            refresh_count = 0;
            paint_values(values[0], values[1]);
            check_pixels(values[0], values[1], bounds);
            assert(refresh_count == 1 && !window_handle.dirty);
            assert(last_x1 == sheet.bx + 12 + 20 && last_y1 == sheet.by + 27 + 48);
            assert(last_x2 == sheet.bx + 12 + 320 && last_y2 == sheet.by + 27 + 132);
        }
    }
    assert(dock_invalidations == 0);
    window.type = XWIN_DOCK;
    window_handle.dirty = false;
    xapi_RefreshWindow(demo_window);
    assert(dock_invalidations == 1);
    info.scry = 240;
    xapi_RefreshPartWindow(demo_window, 0, 0, 100, 24);
    assert(dock_invalidations == 1); // Topbar-only refreshes leave task icons alone.
    xapi_RefreshPartWindow(demo_window, 0, 160, 100, 200);
    assert(dock_invalidations == 2);
}
"""
        gui = "\n".join((
            section("graphics/draw_sheet.cpp", "static bool can_access_sheet_buffer(", "void draw_line("),
            section("kernel/syscall/xapi/xgui.cpp", "static bool xapi_window_content_bounds(",
                    "static bool clip_window_line("),
            section("kernel/syscall/xapi/xgui.cpp", "static void xapi_mark_window_dirty(",
                    "static void xapi_mark_window_full_dirty("),
            section("kernel/syscall/xapi/xgui.cpp", "static bool xapi_draw_fills(", "int do_xapi_DrawLine("),
            section("kernel/syscall/xapi/xgui.cpp", "int do_xapi_DrawRect_fill(", "int do_xapi_DrawRect("),
            section("kernel/syscall/xapi/xgui.cpp", "static SHEET *xapi_prepare_refresh(", "int xapi_doDrawSvg("),
        ))
        demo = section("user/animation_demo.cpp", "static void paint_bar(", "static void paint_labels(")
        source = ("#include <graphics/accel2d.h>\n" + source).replace("PRODUCTION_GUI", gui).replace("PRODUCTION_DEMO", demo)
        with tempfile.TemporaryDirectory(prefix="xj380-animation-demo-") as directory:
            tmp = Path(directory)
            harness = tmp / "test.cpp"
            binary = tmp / "test"
            harness.write_text(source)
            subprocess.run(
                [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                 "-Wno-unused-function", "-fno-strict-aliasing", "-fsanitize=undefined",
                 "-fno-sanitize-recover=all", "-idirafter", str(ROOT / "include"), str(harness),
                 str(ROOT / "kernel/graphics2d/surface.cpp"), str(ROOT / "kernel/graphics2d/cpu.cpp"),
                 "-o", str(binary)],
                check=True, timeout=30,
            )
            for scenario in ("updates", "bounds"):
                with self.subTest(scenario=scenario):
                    subprocess.run([str(binary), scenario], check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
