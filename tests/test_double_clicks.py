"""Run queued reports through the production mouse/GUI path with a delayed worker."""

from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest

from test_graphics_input_queue import LOCK_ADAPTER
from test_graphics_mouse_input import function_source
import test_window_resize_input as fixture


ROOT = Path(__file__).resolve().parents[1]


class DoubleClickTests(unittest.TestCase):
    def test_capture_time_titlebar_ownership_cancellation_and_legacy_messages(self):
        source = (ROOT / "driver/ps2/mouse.cpp").read_text()
        state = re.search(r"typedef struct\s*\{[\s\S]*?\}\s*mouse_dec;",
                          (ROOT / "include/ps2/mouse.h").read_text())[0]
        enums = "\n".join(re.findall(r"enum (?:WindowResizeEdge|MouseCursorShape)\s*\{[\s\S]*?\};", source))
        hit_types = source[source.index("enum class MouseHitKind"):source.index("static MouseHit mouse_hit_test(")]
        constants = "\n".join(re.findall(
            r"^static const (?:int|uint32_t|uint64_t) WINDOW_(?:RESIZE_HOTZONE|TOP_RESIZE_INSET|DRAG_THRESHOLD|"
            r"MIN_CONTENT_WIDTH|MIN_CONTENT_HEIGHT|MOVE_FRAME_INTERVAL_NS|RESIZE_FRAME_INTERVAL_NS) = .*?;", source, re.M))
        toggle = function_source(fixture.ADAPTERS, "static void toggle_window_maximized(")
        adapters = fixture.ADAPTERS.replace(toggle, "")
        adapters = adapters.replace("static uint64_t g_mouse_double_click_speed_ms = 500;",
                                    "static uint64_t g_mouse_double_click_speed_ms = 1000;")
        if "std::vector<NativeMessage> messages" not in adapters:
            adapters = adapters.replace("VOID_ADAPTER(do_message)", "")
            adapters += r'''
struct NativeMessage { uint64_t type, high, low; };
static std::vector<NativeMessage> messages;
static void do_message(uint64_t type, uint64_t high, uint64_t low, void *, void *)
{ messages.push_back({type, high, low}); }
'''
        adapters = adapters.replace(function_source(adapters, "static uint64_t nanoTime("), r'''
static uint64_t clock_ns = 1000000000ULL;
uint64_t nanoTime() { return clock_ns; }
uint64_t graphics_cadence_policy_identity() { return 0; }
static unsigned toggles;
static void toggle_window_maximized(void *, SHEET_INFO *, WINDOWLS *) { ++toggles; }
static int g_mouse_scale_lock;
static uint64_t g_mouse_pointer_speed_percent = 100;
static int64_t g_mouse_scale_remainder_x, g_mouse_scale_remainder_y;
static int get_hor() { return 800; }
static int get_ver() { return 600; }
static int mouse_transform_wheel_delta(int wheel) { return wheel; }
static bool graphics_pointer_capture_input(const GraphicsRawInput &) { return false; }
''')
        adapters = adapters.replace("static void apply_pending_window_move(bool) {}", r'''
static bool desktop_done = true;
static void setBX(SHEET_INFO *, SHEET *s, int x) { s->bx = x; }
static void setBY(SHEET_INFO *, SHEET *s, int y) { s->by = y; }
static bool should_merge_refresh_rects(int, int, int, int, int, int, int, int) { return true; }
static void refresh_window_drag(SHEET_INFO *, int, int, int, int, int, int, uint64_t, bool) {}
static void flush_sheet_damage_queue_now(SHEET_INFO *) {}
static void update_snap_preview(WINDOWLS *) {}
''')
        clamp = "static void clamp_drag_window_position("
        adapters = adapters.replace(function_source(adapters, clamp),
                                    function_source(source[source.rindex(clamp):], clamp))
        for signature in ("static bool window_titlebar_hit(",
                          "static bool window_drag_moved_far_enough("):
            actual = function_source(source, signature)
            if signature == "static bool window_titlebar_hit(":
                actual = function_source(source, "static bool window_can_snap(") + "\n" + actual
            adapters = adapters.replace(function_source(adapters, signature), actual)
        functions = [function_source(source, signature) for signature in (
            "static int mouse_scale_delta_locked(", "static int mouse_scale_delta(",
            "static void mouse_update_button_source(", "static bool apply_pending_window_move(",
            "static bool apply_pending_window_resize(",
            "static uint8_t get_window_resize_edges(", "static WINDOWLS *find_resize_window_at(",
            "static bool is_point_in_window(", "static MouseHit mouse_hit_test(", "static bool desktop_mouse_area_at(",
            "static bool begin_window_resize_drag(", "bool begin_client_window_drag(",
            "static bool activate_window_at(", "static bool process_left_button_down(",
            "static void reset_titlebar_click(", "static void send_pointer_message(",
            "static void cancel_pointer_clicks(", "static bool send_window_mouse_message(",
            "static void process_left_button_press(", "static void process_window_resize_drag(",
            "static void send_window_left_release(", "void process_mouse_button()",
            "void process_mouse_info()", "void mouse_apply_input(")
            if signature != "bool begin_client_window_drag(" or signature in source]
        setup = fixture.HARNESS[:fixture.HARNESS.index("static void report(")]
        main = r'''
static void fresh()
{
    reset(); toggles = 0; clock_ns = 1000000000ULL;
    g_mouse_double_click_speed_ms = 1000;
    graphics_input_publish_absolute_mouse(150, 115, 0, 0, 0);
    graphics_input_reset();
    GraphicsRawInput event{};
    while (graphics_input_pop(&event)) mouse_apply_input(event);
    messages.clear();
}
static void capture(int x, int y, uint8_t buttons, uint64_t at_ms)
{
    clock_ns = at_ms * 1000000ULL;
    graphics_input_publish_absolute_mouse(x, y, buttons, 0, 0);
}
static void click(int x, int y, uint64_t at_ms)
{
    capture(x, y, 1, at_ms);
    capture(x, y, 0, at_ms + 20);
}
static void drain(uint64_t worker_ms)
{
    clock_ns = worker_ms * 1000000ULL;
    GraphicsRawInput event{};
    while (graphics_input_pop(&event)) mouse_apply_input(event);
}
int main()
{
    fresh();
    click(150, 115, 1000); drain(1020);
    click(150, 115, 1150); drain(5000);
    assert(toggles == 1); // A delayed second release still completes this pair.
    click(150, 115, 1300); drain(6000);
    assert(toggles == 1); // Triple-clicking cannot execute twice.

    fresh();
    click(150, 115, 1000); click(150, 115, 2200); drain(5000);
    assert(!toggles); // Draining together cannot turn slow clicks into a double.
    click(150, 115, 2350); drain(7000);
    assert(toggles == 1); // The expired second click becomes the new first click.

    for (uint64_t interval : {999ULL, 1000ULL, 1001ULL})
    {
        fresh(); click(150, 115, 1000); click(150, 115, 1000 + interval); drain(5000);
        assert(toggles == (interval < 1000 ? 1U : 0U));
    }
    fresh(); click(150, 115, 0); click(150, 115, 150); drain(5000);
    assert(toggles == 1);

    fresh();
    click(150, 180, 1000); click(150, 115, 1150); drain(5000);
    assert(!toggles); // A client click never starts a caption pair.
    click(150, 115, 1300); drain(6000); assert(toggles == 1);

    fresh();
    click(150, 180, 1000); click(150, 180, 1150); drain(2000);
    click(150, 115, 4000); drain(6000); assert(!toggles); // No stale double flag.

    fresh();
    click(150, 115, 1000); drain(1020);
    ++window.lifetime_id; // A newly allocated window at the same address.
    click(150, 115, 1150); drain(2000); assert(!toggles);
    click(150, 115, 1300); drain(3000); assert(toggles == 1);

    fresh();
    click(150, 115, 1000); click(170, 115, 1150); drain(2000); assert(!toggles);
    click(171, 116, 1300); drain(3000); assert(toggles == 1);

    fresh();
    click(150, 115, 1000); drain(1020);
    capture(150, 115, 1, 1150); capture(156, 115, 0, 1170); drain(2000);
    assert(!toggles && !ms_dec.first_click); // Release-only final movement counts as drag.
    assert(sheet.bx == 106 && sheet.by == 100);
    click(156, 115, 1300); drain(3000); assert(!toggles);
    click(156, 115, 1450); drain(4000); assert(toggles == 1);

    fresh();
    capture(150, 115, 1, 1000); drain(1000);
    capture(166, 125, 1, 1005); drain(1005);
    assert(sheet.bx == 116 && sheet.by == 110);
    capture(174, 130, 1, 1010); drain(1010);
    assert(ms_dec.win_move_pending && sheet.bx == 116 && sheet.by == 110);
    capture(182, 135, 0, 1015); drain(1015);
    assert(sheet.bx == 132 && sheet.by == 120); // Replace the paced (124,115) position.
    assert(!ms_dec.win_move_pending && !ms_dec.win_move_lock && !ms_dec.first_click);

    fresh();
    capture(150, 115, 1, 1000); capture(153, 117, 0, 1020); drain(2000);
    assert(sheet.bx == 100 && sheet.by == 100 && ms_dec.first_click);
    click(153, 117, 1150); drain(3000); assert(toggles == 1);

    fresh();
    capture(150, 115, 1, 1000); capture(150, 0, 0, 1020); drain(2000);
    assert(sheet.bx == 100 && sheet.by == 0 && !ms_dec.win_move_lock);

    fresh();
    click(150, 115, 1000); drain(1020);
    click(200, 100, 1150); drain(2000); // Resize hotzone cannot supply a caption click.
    click(150, 115, 1300); drain(3000); assert(!toggles);

    fresh();
    capture(150, 180, 1, 1000); capture(150, 115, 0, 1020); drain(2000);
    click(150, 115, 1150); drain(3000); assert(!toggles); // Press must be in the caption too.

    fresh();
    click(150, 115, 1000); drain(1020);
    intercept_press = true; click(150, 115, 1150); drain(2000); intercept_press = false;
    click(150, 115, 1300); drain(3000); assert(!toggles);

    fresh();
    click(150, 115, 1000); drain(1020);
    graphics_input_reset(); drain(1100);
    click(150, 115, 1150); drain(2000); assert(!toggles);
    click(150, 115, 1300); drain(3000); assert(toggles == 1);

    fresh();
    window.timed_pointer_input = true;
    click(150, 180, 1000); drain(8000);
    unsigned clicks = 0;
    uint64_t previous_sequence = 0;
    for (const auto &message : messages)
    {
        uint64_t type = message.type, high = message.high, low = message.low, time = 0, sequence = 0;
        assert(xapi_DecodePointerMessage(&type, &high, &low, &time, &sequence));
        assert((int64_t)high == 38 && (int64_t)low == 53);
        assert(sequence >= previous_sequence); previous_sequence = sequence;
        if (type == MSG_LBUTTON) { ++clicks; assert(time == 1020000000ULL); }
    }
    assert(clicks == 1);
    messages.clear();
    graphics_input_reset(); drain(9000);
    assert(messages.size() == 1);
    uint64_t type = messages[0].type, high = messages[0].high, low = messages[0].low, time = 0;
    assert(xapi_DecodePointerMessage(&type, &high, &low, &time, nullptr) && type == MSG_POINTER_CANCEL);

    fresh();
    click(150, 180, 1000); drain(8000);
    for (const auto &message : messages) assert(!(message.type & XPOINTER_MESSAGE_FLAG));
    std::puts("Queued double clicks: capture time, strict boundary, ownership, lifetime, drag/cancel and legacy ABI PASS");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-double-clicks-") as directory:
            work = Path(directory)
            (work / "cpu").mkdir()
            (work / "cpu/lock.h").write_text(LOCK_ADAPTER)
            frame_header = (ROOT / "include/graphics/window/window.h").read_text()
            frame_signature = "static inline bool window_has_server_frame("
            frame = (function_source(frame_header, frame_signature) if frame_signature in frame_header else
                     "static bool window_has_server_frame(const WINDOWLS *w) { return w && w->type == XWIN_NORMAL; }")
            harness = work / "clicks.cpp"
            harness.write_text("\n".join(["#include <graphics/raw_input.h>", fixture.PREFIX, frame, state,
                                         enums, hit_types, constants, adapters, *functions, setup, main]))
            executable = work / "clicks"
            subprocess.run(["g++", "-std=c++17", "-O1", "-g", "-fsanitize=address,undefined",
                            "-fno-pie", "-no-pie", "-fno-omit-frame-pointer", "-I", str(work),
                            "-I", str(ROOT / "tests"), "-idirafter", str(ROOT / "include"),
                            str(ROOT / "graphics/raw_input.cpp"), str(harness), "-o", str(executable)],
                           check=True, timeout=60)
            subprocess.run([str(executable)], check=True, timeout=20,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})

    def test_pointer_header_is_shared_and_preserves_signed_positions(self):
        self.assertEqual((ROOT / "include/xpointer.h").read_bytes(),
                         (ROOT / "user/xapi/include/xpointer.h").read_bytes())
        program = r'''
#include <stdint.h>
#include <assert.h>
#include "xpointer.h"
int main(void)
{
    uint64_t type = xpointer_message_type(12, XPOINTER_SEQUENCE_MASK + 9);
    const int32_t minimum = -2147483647 - 1, maximum = 2147483647;
    uint64_t high = 0, low = xpointer_message_position(minimum, maximum), time = 99, sequence = 0;
    assert(xapi_DecodePointerMessage(&type, &high, &low, &time, &sequence));
    assert(type == 12 && time == 0 && sequence == 8);
    assert((int64_t)high == minimum && (int64_t)low == maximum);
    assert(!xapi_DecodePointerMessage(&type, &high, &low, &time, &sequence));
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-pointer-abi-") as directory:
            work = Path(directory)
            (work / "pointer.c").write_text(program)
            for compiler, standard in (("gcc", "c11"), ("g++", "c++11")):
                executable = work / compiler
                subprocess.run([compiler, "-std=" + standard, "-Wall", "-Wextra", "-Werror",
                                "-I", str(ROOT / "include"), str(work / "pointer.c"), "-o", str(executable)],
                               check=True, timeout=30)
                subprocess.run([str(executable)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
