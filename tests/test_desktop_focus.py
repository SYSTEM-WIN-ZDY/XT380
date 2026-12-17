"""Run production sheet hits and mouse gestures against desktop, windows and shell overlays."""

from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest

from test_graphics_mouse_input import function_source


ROOT = Path(__file__).resolve().parents[1]


class DesktopFocusTests(unittest.TestCase):
    def test_focus_gestures_and_overlay_isolation(self):
        mouse = (ROOT / "driver/ps2/mouse.cpp").read_text()
        sheet = (ROOT / "graphics/sheet.cpp").read_text()
        dock = (ROOT / "graphics/desktop.cpp").read_text()
        window = (ROOT / "graphics/window/windowm.cpp").read_text()
        header = (ROOT / "include/ps2/mouse.h").read_text()
        state = re.search(r"typedef struct\s*\{[\s\S]*?\}\s*mouse_dec;", header)[0]
        types = mouse[mouse.index("enum class MouseHitKind"):mouse.index("static MouseHit mouse_hit_test(")]
        enums = "\n".join(re.findall(r"enum (?:WindowResizeEdge|MouseCursorShape)\s*\{[\s\S]*?\};", mouse))
        constants = "\n".join(re.findall(
            r"^static const (?:int|uint32_t|uint64_t) WINDOW_(?:RESIZE_HOTZONE|TOP_RESIZE_INSET|DRAG_THRESHOLD|"
            r"MIN_CONTENT_WIDTH|MIN_CONTENT_HEIGHT|RESIZE_FRAME_INTERVAL_NS) = .*?;", mouse, re.M))
        window_header = (ROOT / "include/graphics/window/window.h").read_text()
        sources = [function_source(window_header, "static inline bool window_has_server_frame(")]
        sources += [function_source(window, s) for s in (
            "bool window_contains(", "WINDOWLS *sht_found_win(", "WINDOWLS *sht_found_win_by_type(")]
        sources += [function_source(sheet, s) for s in (
            "static inline bool is_point_in_sheet_rect(", "static inline bool is_sheet_pixel_opaque_at(",
            "SHEET *hit_test_sheet(", "SHEET *found_sheetmb(")]
        sources += [function_source(dock, "void focus_window_dock(")]
        sources += [function_source(mouse, s) for s in (
            "static void mouse_update_button_source(", "static inline bool sheet_point_in_rect(",
            "static bool sheet_pixel_visible_at(", "static uint8_t cursor_shape_for_resize_edges(",
            "static bool apply_pending_window_resize(", "static uint8_t get_window_resize_edges(",
            "static WINDOWLS *find_resize_window_at(", "static void reset_titlebar_click(",
            "static bool window_drag_moved_far_enough(",
            "static void send_pointer_message(", "static bool send_desktop_mouse_message(",
            "static MouseHit mouse_hit_test(", "static bool desktop_mouse_area_at(",
            "static void send_desktop_pointer_move(", "static bool open_desktop_context_menu(",
            "static bool begin_window_resize_drag(", "static bool activate_window_at(",
            "static bool process_left_button_down(", "static bool send_window_mouse_message(",
            "static void process_left_button_press(", "static void process_right_button_press(",
            "static void process_middle_button_press(", "static void process_window_resize_drag(",
            "static void send_window_left_release(", "void process_mouse_button()", "void process_mouse_info()")]
        with tempfile.TemporaryDirectory(prefix="xj380-desktop-focus-") as directory:
            work = Path(directory)
            (work / "mouse_state.inc").write_text(state + "\n" + enums + "\n" + types + "\n" + constants)
            (work / "mouse_production.inc").write_text("\n\n".join(sources))
            executable = work / "focus"
            subprocess.run([
                os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-unused-variable", "-Wno-sign-compare",
                "-Wno-missing-field-initializers", "-fno-pie", "-no-pie",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                str(ROOT / "tests/desktop_focus_harness.cpp"), "-o", str(executable),
            ], check=True, timeout=60)
            subprocess.run([str(executable)], check=True, timeout=30, env={**os.environ,
                "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
