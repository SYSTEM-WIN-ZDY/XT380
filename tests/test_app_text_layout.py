"""Exercise application row/cell layout with font metrics supplied by the ABI."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_login_lifecycle import XAPI_STUB

ROOT = Path(__file__).resolve().parents[1]


class ApplicationTextLayoutTests(unittest.TestCase):
    def test_reference_rows_and_terminal_cells_share_font_metrics(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = r'''
#include <cassert>
#include <string>
#include <xtext_layout.h>
static int recorded_x, recorded_y, queries;
static XTextStyle recorded_style;
static XTextRect recorded_clip;
static bool clipped;
static std::string recorded_text;
INT64 xapi_GetTextMetrics(const XTextStyle *style, const char *text, XTextMetrics *out)
{
    ++queries;
    *out = {};
    if (style->font == XTEXT_FONT_MONO)
    {
        out->ascent = 17; out->descent = 5; out->line_height = 24; out->ch_width = 9;
        out->reference_top = -12; out->reference_bottom = 0;
        out->ink_left = -1;
    }
    else
    {
        out->ascent = style->size + 2;
        out->descent = style->size / 3;
        out->line_height = style->size + 8;
        out->reference_top = -(INT32)style->size;
        out->reference_bottom = 2;
        out->ink_left = 2;
        out->ch_width = style->size / 2;
    }
    int width = 0, maximum = 0, rows = 1;
    for (const unsigned char *p = (const unsigned char *)text; p && *p; ++p)
    {
        if (*p == '\n') { if (width > maximum) maximum = width; width = 0; ++rows; }
        else if ((*p & 0xc0) != 0x80) width += out->ch_width;
    }
    if (width > maximum) maximum = width;
    out->advance_x = width;
    out->ink_right = out->ink_left + maximum;
    int overhang = text && !strcmp(text, "overhang") ? style->size / 3 : 0;
    out->ink_top = -overhang;
    out->ink_bottom = out->reference_bottom - out->reference_top + (rows - 1) * out->line_height + overhang;
    return 0;
}
INT64 xapi_GetTextPosition(const XTextStyle *, const char *, UINT32 offset, INT32 *position)
{
    *position = offset ? (INT32)offset * 9 - 3 : 0;
    return 0;
}
void xapi_DrawTextTop(HDLE, INT32 x, INT32 y, char *, UINT32, UINT32)
{ recorded_x = x; recorded_y = y; }
void xapi_DrawMonoTextTop(HDLE, INT32 x, INT32 y, char *, UINT32)
{ recorded_x = x; recorded_y = y; }
INT64 xapi_DrawTextEx(HDLE, INT32 x, INT32 y, const char *text, const XTextStyle *style,
                      UINT32, const XTextRect *clip)
{
    recorded_style = *style;
    recorded_x = x; recorded_y = y;
    recorded_text = text;
    clipped = clip != nullptr;
    if (clip) recorded_clip = *clip;
    return 0;
}
static void clip_is(int x, int y, int width, int height)
{
    assert(clipped && recorded_clip.x == x && recorded_clip.y == y);
    assert(recorded_clip.width == width && recorded_clip.height == height);
}
int main()
{
    assert(sizeof(XTextStyle) == 24 && sizeof(XTextMetrics) == 64);
    xtext_draw_ui_row(1, 7, 40, 30, (char *)"中文 Hgj", 12, 0);
    assert(recorded_x == 7 && recorded_y == 48);
    xtext_draw_ui_row(1, 7, 40, 30, (char *)"中文 Hgj", 24, 0);
    assert(recorded_y == 42);
    xtext_draw_mono_row(1, 7, 40, 30, (char *)"Hgj", 0);
    assert(recorded_y == 49);
    assert(xtext_reference_position(XTEXT_FONT_UI, 12, "AV", 1) == 4);
    const XTextMonoCell &cell = xtext_mono_cell();
    assert(cell.width == 9 && cell.height == 24 && cell.baseline == 18);
    int before = queries;
    xtext_draw_mono_line(1, 8, 4, "Hgj 中文", 0);
    assert(recorded_x == 8 && recorded_y == 22 && !clipped);
    assert(recorded_style.font == XTEXT_FONT_MONO && recorded_style.anchor == XTEXT_ANCHOR_BASELINE);
    xtext_draw_mono_line(1, 26, 28, "gj", 0);
    assert(recorded_x == 26 && recorded_y == 46 && queries == before);

    // All alignments keep the exact caller's rectangle as the clip. Horizontal
    // placement uses visible bounds while every label shares the reference top.
    for (int alignment = XTEXT_ALIGN_LEFT; alignment <= XTEXT_ALIGN_RIGHT; ++alignment)
    {
        assert(xtext_draw_ui_rect(1, 10, 20, 100, 30, "AV", 12, 0,
                                 (XTextHorizontalAlignment)alignment) == 12);
        int expected[] = {10, 54, 98};
        assert(recorded_x == expected[alignment] && recorded_y == 28);
        assert(recorded_style.anchor == XTEXT_ANCHOR_REFERENCE);
        clip_is(10, 20, 100, 30);
    }
    // Width and height independently fit the full run, without stretching.
    assert(xtext_draw_ui_rect(1, 10, 20, 21, 30, "WWWW", 12, 0, XTEXT_ALIGN_LEFT, 8) == 11);
    clip_is(10, 20, 21, 30);
    assert(xtext_draw_ui_rect(1, 10, 20, 200, 8, "A", 12, 0, XTEXT_ALIGN_LEFT, 4) == 6);
    assert(recorded_y == 20);
    // A reference that fits can still have accent/descender overhang outside
    // the box. Fitting must consider the actual run above and below that anchor.
    assert(xtext_draw_ui_rect(1, 10, 20, 200, 20, "overhang", 12, 0, XTEXT_ALIGN_LEFT, 4) == 11);
    assert(recorded_y == 23);
    assert(xtext_draw_ui_rect(1, 10, 20, 200, 28, "A\nB", 12, 0, XTEXT_ALIGN_LEFT, 4) == 9);
    assert(recorded_y == 20 && recorded_text == "A\nB");
    clip_is(10, 20, 200, 28);
    // At minimum size the renderer still clips exactly to the layout box.
    assert(xtext_draw_ui_rect(1, 10, 20, 3, 4, "long", 12, 0, XTEXT_ALIGN_CENTER, 8) == 8);
    clip_is(10, 20, 3, 4);
    char wrapped[128];
    assert(xtext_wrap_ui("alpha beta", 10, 30, wrapped, sizeof(wrapped)));
    assert(!strcmp(wrapped, "alpha\nbeta"));
    assert(xtext_wrap_ui("中文字符", 10, 10, wrapped, sizeof(wrapped)));
    assert(!strcmp(wrapped, "中文\n字符"));
    assert(xtext_draw_ui_wrapped_rect(1, 10, 20, 30, 40, "alpha beta", 10, 0, 8) == 10);
    assert(recorded_text == "alpha\nbeta" && recorded_y == 25);
    clip_is(10, 20, 30, 40);
    xtext_draw_mono_rect(1, 10, 20, 50, 30, "Hi", 0);
    assert(recorded_x == 26 && recorded_y == 29);
    assert(recorded_style.font == XTEXT_FONT_MONO && recorded_style.anchor == XTEXT_ANCHOR_REFERENCE);
    clip_is(10, 20, 50, 30);
}

'''
        with tempfile.TemporaryDirectory(prefix="xj380-app-text-") as directory:
            tmp = Path(directory)
            (tmp / "x3api.h").write_text(XAPI_STUB)
            (tmp / "xtext.h").write_bytes((ROOT / "user/xapi/include/xtext.h").read_bytes())
            (tmp / "layout.cpp").write_text(source)
            binary = tmp / "layout"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(tmp),
                            "-I", str(ROOT / "user/include"), str(tmp / "layout.cpp"), "-o", str(binary)],
                           check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
