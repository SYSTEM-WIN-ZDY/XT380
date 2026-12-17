"""Exercise the production text input control with host drawing adapters."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class TextInputBoxTests(unittest.TestCase):
    def test_navigation_editing_and_viewport(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-text-input-") as directory:
            tmp = Path(directory)

            def stub(path, text):
                target = tmp / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(text)

            for name in ("ime_utf8.h", "xime.h", "xclipboard.h", "graphics/components/text_input_box.h"):
                stub(name, (ROOT / "include" / name).read_text())
            stub("graphics/window/paint.h", "#pragma once\n#include <graphics/sheet.h>\ninline void window_paint_note_control_change(SHEET *) {}\n"
                 "inline bool window_paint_manages_controls(SHEET *) { return false; }\n"
                 "inline bool window_paint_render_control(SHEET *, int, int, int, int, void (*)(SHEET *, void *), void *) { return false; }\n")
            stub("graphics/window_gpu.h", "#pragma once\nstruct SHEET;\n"
                 "inline int window_gpu_materialize_sheet(SHEET *) { return 0; }\n")
            stub("clipboard.h", "#pragma once\n#include <xclipboard.h>\n"
                 "XClipResult clipboard_set_text(const char *, uint64_t);\n")
            stub("graphics/sheet.h", """
#pragma once
#include <cstddef>
#include <cstdint>
struct SHEET { int bx, by; };
struct SHEET_INFO {};
struct SHEET_BUFFER {
    uint8_t r, g, b, a;
    SHEET_BUFFER(uint32_t value = 0) : r(value), g(0), b(0), a(255) {}
    bool operator==(uint32_t value) const { return r == value; }
};
extern SHEET_INFO *sht_img;
uint32_t getBX(SHEET_INFO *, SHEET *);
uint32_t getBY(SHEET_INFO *, SHEET *);
SHEET *found_sheet_byid(SHEET_INFO *, SHEET *);
void draw_rect(SHEET_INFO *, SHEET *, int, int, int, int, const SHEET_BUFFER &);
void draw_line(SHEET_INFO *, SHEET *, int, int, int, int, const SHEET_BUFFER &);
void refresh_part_sheet(SHEET_INFO *, int, int, int, int);
""")
            stub("graphics/window/window.h", "#pragma once\nstruct WINDOWLS { SHEET *w_sheet; };\n")
            stub("global_color.h", "#pragma once\nenum { BGRAY, WIN_BLUE, WHITE, BLACK, SKY_BLUE };\n")
            stub("krlibc.h", "#include <cstdlib>\n#include <cstring>\n")
            keyboard = (ROOT / "include/ps2/keyboard.h").read_text()
            keys = re.search(r"enum special_key_code\s*\{.*?\};", keyboard, re.S).group(0)
            stub("proto.hpp", "#pragma once\n" + keys)
            messages = (ROOT / "include/syscall/pxapi.h").read_text()
            stub("syscall/pxapi.h", "\n".join(re.findall(r"^#define\s+MSG_\w+\s+\d+.*$", messages, re.M)))
            stub("ttf.h", """
#pragma once
#include <xtext.h>
bool text_measure(const char *, int, bool, XTextMetrics *);
int text_prefix_advance(const char *, size_t, int, bool = false);
bool ttf_text_draw(SHEET *, const XTextRequest *, const char *, XTextMetrics *);
bool text_draw_centered(SHEET *, const char *, SHEET_BUFFER, int, int, int, int, int, bool = false);
uint64_t calc_ttf_length(char *, int);
void print_box_ttfl_deferred(SHEET_INFO *, SHEET *, char *, SHEET_BUFFER, unsigned, unsigned, int, uint32_t *);
""")
            stub("xtext.h", (ROOT / "include/xtext.h").read_text())
            stub("graphics/text_layout.h", (ROOT / "include/graphics/text_layout.h").read_text())
            binary = tmp / "text-input-test"
            subprocess.run(
                [compiler, "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(tmp),
                 str(ROOT / "tests/text_input_box_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


if __name__ == "__main__":
    unittest.main()
