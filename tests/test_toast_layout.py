"""Check native notification line metrics, UTF-8 continuation and mixed-height stacking."""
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


class ToastLayoutTests(unittest.TestCase):
    def test_multilingual_lines_and_mixed_height_panels(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "graphics/toast.cpp").read_text()
        names = ("static size_t toast_utf8_safe_len(", "static size_t toast_strlen(",
                 "static void toast_copy_trunc(", "static int toast_reference_height(",
                 "static int toast_line_step(", "static int toast_body_y(", "static int toast_content_height(",
                 "static void toast_first_line(", "static size_t toast_fit_text(",
                 "static const char *toast_skip_line_space(", "static void toast_draw_text_block(",
                 "static void toast_layout_entry(")
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include "include/user/dock_settings.h"
using Rune = uint32_t;
static int chartorune(Rune *rune, const char *text) {
    unsigned char first = *text; *rune = first;
    return first < 128 ? 1 : first < 224 ? 2 : first < 240 ? 3 : 4;
}
struct SHEET { int x, y; };
struct SHEET_BUFFER { unsigned r, g, b, a; };
struct SHEET_INFO { unsigned scrx, scry; };
static SHEET_INFO screen{1024, 768};
static SHEET_INFO *sht_img = &screen;
struct XTextMetrics { int reference_top, reference_bottom, line_height; };
static bool text_measure(const char *, int size, bool, XTextMetrics *out) {
    *out = {-size - 2, 2, size * 2 + 3}; return true;
}
static int text_advance(const char *text, int size) {
    unsigned glyphs = 0; Rune rune;
    for (const char *p = text; *p;) { p += chartorune(&rune, p); ++glyphs; }
    return glyphs * size;
}
struct Line { std::string text; int y; };
static std::vector<Line> lines;
static bool text_draw_label(SHEET *, const char *text, SHEET_BUFFER, int, int y, int) {
    lines.push_back({text, y}); return true;
}
static void setBX(SHEET_INFO *, SHEET *sheet, int x) { sheet->x = x; }
static void setBY(SHEET_INFO *, SHEET *sheet, int y) { sheet->y = y; }
static void refresh_part_sheet(SHEET_INFO *, int, int, int, int) {}
static constexpr int TOAST_PADDING = 12, TOAST_GAP = 10;
static constexpr int TOAST_HEIGHT_NO_ACTIONS = 86, TOAST_HEIGHT_WITH_ACTIONS = 114, TOAST_BUTTON_H = 22;
struct ToastEntry { bool used; SHEET *sheet; int bx, by, width, height; };
static struct { ToastEntry entries[3]; } g_toast_mgr;
''' + "\n\n".join(function(source, name) for name in names) + r'''
int main() {
    SHEET sheet{};
    toast_draw_text_block(&sheet, 0, 20, 11, "中文测试后续", {}, 33);
    assert(lines.size() == 2 && lines[0].text == "中文测" && lines[1].text == "试后续");
    assert(lines[1].y - lines[0].y == 25);
    lines.clear();
    toast_draw_text_block(&sheet, 0, 20, 11, "Hello\r\n中文\nignored", {}, 300);
    assert(lines.size() == 2 && lines[0].text == "Hello" && lines[1].text == "中文");
    int normal = toast_content_height(false), actions = toast_content_height(true);
    assert(normal >= toast_body_y() + 25 + 15 + 12);
    assert(actions >= normal + TOAST_BUTTON_H + 10);
    SHEET sheets[3] = {};
    for (int i = 0; i < 3; ++i) {
        g_toast_mgr.entries[i] = {true, &sheets[i], 0, 0, 336, i == 1 ? actions : normal};
        toast_layout_entry(&g_toast_mgr.entries[i], i);
        assert(sheets[i].x + g_toast_mgr.entries[i].width == 832);
    }
    assert(sheets[0].y == XJ380_SHORTCUT_BAR_HEIGHT + TOAST_GAP);
    for (int i = 1; i < 3; ++i)
        assert(sheets[i].y == sheets[i - 1].y + g_toast_mgr.entries[i - 1].height + TOAST_GAP);

    screen.scrx = 801;
    g_toast_mgr.entries[1] = g_toast_mgr.entries[2];
    toast_layout_entry(&g_toast_mgr.entries[0], 0);
    toast_layout_entry(&g_toast_mgr.entries[1], 1);
    assert(sheets[0].x + g_toast_mgr.entries[0].width == 650);
    assert(sheets[2].x == sheets[0].x && sheets[2].y == sheets[0].y + normal + TOAST_GAP);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-toast-layout-") as directory:
            tmp = Path(directory)
            cpp = tmp / "toast.cpp"
            cpp.write_text(harness)
            binary = tmp / "toast"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT),
                            str(cpp), "-o", str(binary)], check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
