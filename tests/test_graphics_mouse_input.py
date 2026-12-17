"""Compile the actual mouse producer/adapter functions with the actual raw queue."""

from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest

from test_graphics_input_queue import LOCK_ADAPTER


ROOT = Path(__file__).resolve().parents[1]


def function_source(source, signature):
    start = source.index(signature)
    brace = source.index("{", start)
    tokens = re.compile(r'//[^\n]*|/\*[\s\S]*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|[{}]')
    depth = 0
    for match in tokens.finditer(source, brace):
        if match.group() == "{":
            depth += 1
        elif match.group() == "}":
            depth -= 1
            if depth == 0:
                return source[start:match.end()]
    raise AssertionError("Unterminated production function: " + signature)


PREFIX = r"""
#include <graphics/raw_input.h>
#include <cpu/lock.h>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
struct SHEET;
struct WINDOWLS;
using WINDOWLSP = WINDOWLS *;
"""

DEPENDENCIES = r"""
mouse_dec ms_dec {};
static uint64_t ps2_current_irq_sequence, ps2_current_irq_ns, ps2_current_input_sequence;
static uint64_t ps2_current_irq_identity;
MouseType type = Standard;
int mouse_x = 0, mouse_y = 0;
static uint8_t g_ps2_mouse_buttons, g_usb_mouse_buttons;
static bool g_desktop_left_pressed, g_desktop_left_dragged, g_desktop_middle_pressed;
static spin_t g_mouse_button_lock = SPIN_INIT;
static spin_t g_mouse_scale_lock = SPIN_INIT;
static volatile uint64_t g_mouse_pointer_speed_percent = 100;
static int64_t g_mouse_scale_remainder_x, g_mouse_scale_remainder_y;
static unsigned hidden_previews;
static int wheel_multiplier = 1;
static std::vector<int> wheel_inputs;
struct Applied { int x, y, buttons, scroll; uint8_t down, up; };
static std::vector<Applied> applied;
uint64_t nanoTime() { return 1000000000ULL; }
static bool graphics_pointer_capture_input(const GraphicsRawInput &) { return false; }
static void send_wayland_pointer(int, int, uint8_t, int, bool reset) { assert(reset); }
static void cancel_pointer_clicks() { ms_dec.first_click = ms_dec.double_click = false; }
static int get_hor() { return 100; }
static int get_ver() { return 80; }
static void hide_snap_preview() { ++hidden_previews; }
static void send_wayland_pointer(int, int, uint8_t down, int wheel, bool moved, bool cancel)
{
    assert(cancel && !down && !wheel && !moved);
}
extern "C" int mouse_transform_wheel_delta(int wheel)
{
    assert(test_irqs_enabled);
    wheel_inputs.push_back(wheel);
    return wheel * wheel_multiplier;
}
// Record the real adapter's publication boundary. Window hit-testing/drawing
// is not reimplemented here; another dispatcher test exercises that consumer.
static void process_mouse_info()
{
    assert(test_irqs_enabled && ms_dec.need_flush);
    applied.push_back({mouse_x, mouse_y, ms_dec.btn, ms_dec.scroll,
                       ms_dec.pending_btn_down, ms_dec.pending_btn_up});
    ms_dec.pending_btn_down = ms_dec.pending_btn_up = 0;
    ms_dec.scroll = 0;
    ms_dec.need_flush = false;
}
"""

HARNESS = r"""
static GraphicsRawInput pop()
{
    GraphicsRawInput event {};
    assert(graphics_input_pop(&event));
    return event;
}

static void empty()
{
    GraphicsRawInput event {};
    assert(!graphics_input_pop(&event));
}

static void fresh(int x = 50, int y = 40)
{
    graphics_input_publish_mouse(0, 0, 0, 0, 0, 0);
    graphics_input_publish_mouse(0, 0, 0, 0, 1, 0);
    graphics_input_reset();
    const auto event = pop();
    assert(event.kind == GraphicsRawInputKind::Resync);
    ms_dec = {};
    ms_dec.phase = 1;
    ms_dec.sht_now = reinterpret_cast<SHEET *>(0xa);
    type = Standard;
    mouse_x = x; mouse_y = y;
    g_mouse_pointer_speed_percent = 100;
    g_mouse_scale_remainder_x = g_mouse_scale_remainder_y = 0;
    wheel_multiplier = 1;
    mouse_apply_input(event);
    applied.clear(); wheel_inputs.clear(); hidden_previews = 0;
    empty();
    graphics_input_take_overflow();
}

static void unchanged(int x, int y, int buttons)
{
    assert(mouse_x == x && mouse_y == y && ms_dec.btn == buttons);
    assert(ms_dec.pending_btn_down == 0 && ms_dec.pending_btn_up == 0 && ms_dec.scroll == 0);
    assert(applied.empty() && wheel_inputs.empty());
}

static void packet(uint8_t header, uint8_t dx, uint8_t dy)
{
    assert(!mousedecode(header));
    assert(!mousedecode(dx));
    assert(mousedecode(dy));
}

static void complete_reports_and_key_barrier()
{
    fresh();
    ms_dec.phase = 0;
    assert(!mousedecode(0xfa) && ms_dec.phase == 1);
    packet(0x09, 10, 0);  // Press at x=60 when consumed.
    packet(0x08, 5, 0);   // Release at x=65.
    const ImeRawKey key {101, 's', 0xa, 0};
    graphics_input_publish_key(key);
    packet(0x19, 236, 0); // A second press at x=45, not a collapsed final snapshot.
    packet(0x08, 0, 0);
    unchanged(50, 40, 0);
    const auto down = pop();
    assert(down.kind == GraphicsRawInputKind::Mouse && down.dx == 10 && down.source == 0);
    assert(down.captured_sheet == 0xa);
    mouse_apply_input(down);
    assert(applied.back().x == 60 && applied.back().buttons == 1 && applied.back().down == 1);
    mouse_apply_input(pop());
    assert(applied.back().x == 65 && applied.back().buttons == 0 && applied.back().up == 1);
    const auto middle = pop();
    assert(middle.kind == GraphicsRawInputKind::Key && middle.key.value == 's');
    assert(mouse_x == 65 && ms_dec.btn == 0 && applied.size() == 2);
    mouse_apply_input(pop());
    assert(applied.back().x == 45 && applied.back().down == 1);
    mouse_apply_input(pop());
    assert(applied.back().x == 45 && applied.back().up == 1 && applied.size() == 4);
    empty();
}

static void packet_sizes_and_wheel()
{
    fresh(5, 6);
    packet(0x28, 2, 255); // Standard three-byte packet: negative device Y means positive screen Y.
    unchanged(5, 6, 0);
    const auto standard = pop();
    assert(standard.dx == 2 && standard.dy == 1 && standard.wheel == 0);
    mouse_apply_input(standard);
    assert(mouse_x == 7 && mouse_y == 7);

    fresh(5, 6);
    type = OnlyScroll;
    assert(!mousedecode(0x09));
    assert(!mousedecode(3));
    assert(!mousedecode(4) && ms_dec.phase == 4);
    empty(); // An incomplete four-byte packet must publish neither movement nor a button edge.
    unchanged(5, 6, 0);
    assert(mousedecode(255));
    unchanged(5, 6, 0);
    const auto scroll = pop();
    assert(scroll.dx == 3 && scroll.dy == -4 && scroll.buttons == 1 && scroll.wheel == 1);
    wheel_multiplier = -2;
    mouse_apply_input(scroll);
    assert(mouse_x == 8 && mouse_y == 2 && applied.back().scroll == -2);
    assert(wheel_inputs.size() == 1 && wheel_inputs.front() == 1);

    fresh();
    type = FiveButton;
    assert(!mousedecode(0x08) && !mousedecode(0) && !mousedecode(0));
    empty();
    assert(mousedecode(1));
    const auto five = pop();
    assert(five.wheel == -1 && five.dx == 0 && five.dy == 0);
    mouse_apply_input(five);
    assert(applied.back().scroll == -1);
    empty();
}

static void sources_scaling_and_clamping()
{
    fresh();
    packet(0x09, 0, 0);
    mouse_inject_report(0, 0, 1, 0);
    packet(0x08, 0, 0);
    mouse_inject_report(0, 0, 0, 0);
    unchanged(50, 40, 0);
    mouse_apply_input(pop());
    assert(applied.back().buttons == 1 && applied.back().down == 1);
    mouse_apply_input(pop());
    assert(applied.back().buttons == 1 && applied.back().down == 0 && applied.back().up == 0);
    mouse_apply_input(pop());
    assert(applied.back().buttons == 1 && applied.back().down == 0 && applied.back().up == 0);
    mouse_apply_input(pop());
    assert(applied.back().buttons == 0 && applied.back().up == 1);

    fresh(0, 10);
    mouse_inject_report(-1000, 0, 0, 0);
    mouse_inject_report(1, 0, 0, 0);
    unchanged(0, 10, 0);
    mouse_apply_input(pop());
    assert(mouse_x == 0);
    mouse_apply_input(pop());
    assert(mouse_x == 1); // Merging deltas would incorrectly leave x=0.

    fresh(98, 78);
    mouse_inject_report(10, 10, 0, 0);
    mouse_inject_report(-1, -1, 0, 0);
    mouse_apply_input(pop());
    assert(mouse_x == 99 && mouse_y == 79);
    mouse_apply_input(pop());
    assert(mouse_x == 98 && mouse_y == 78);

    fresh(0, 20);
    g_mouse_pointer_speed_percent = 150;
    for (unsigned i = 0; i < 3; ++i) mouse_inject_report(1, -1, 0, 0);
    unchanged(0, 20, 0);
    mouse_apply_input(pop()); assert(mouse_x == 1 && mouse_y == 19);
    mouse_apply_input(pop()); assert(mouse_x == 3 && mouse_y == 17);
    mouse_apply_input(pop()); assert(mouse_x == 4 && mouse_y == 16);
    empty();
}

static void resync_has_no_synthetic_click()
{
    fresh(20, 30);
    packet(0x09, 0, 0);
    mouse_inject_report(0, 0, 2, 0);
    mouse_apply_input(pop()); mouse_apply_input(pop());
    assert(ms_dec.btn == 3);
    ms_dec.left = ms_dec.right = ms_dec.center = true;
    ms_dec.left_release_pending = true;
    ms_dec.left_press_window = ms_dec.left_release_window = reinterpret_cast<WINDOWLS *>(0xb);
    ms_dec.right_press_window = ms_dec.middle_press_window = reinterpret_cast<WINDOWLS *>(0xc);
    g_desktop_left_pressed = g_desktop_left_dragged = g_desktop_middle_pressed = true;
    ms_dec.win_move_lock = ms_dec.win_resize_lock = true;
    ms_dec.win_move_pending = ms_dec.win_resize_pending = true;
    ms_dec.scroll = 7;
    const auto callbacks = applied.size();
    graphics_input_reset();
    const auto reset = pop();
    assert(reset.kind == GraphicsRawInputKind::Resync);
    mouse_apply_input(reset);
    assert(applied.size() == callbacks && hidden_previews == 1); // No hit-test/click publication.
    assert(mouse_x == 20 && mouse_y == 30 && ms_dec.btn == 3 && ms_dec.last_btn == 3);
    assert(!ms_dec.left && !ms_dec.right && !ms_dec.center && !ms_dec.left_release_pending);
    assert(!ms_dec.left_press_window && !ms_dec.left_release_window);
    assert(!ms_dec.right_press_window && !ms_dec.middle_press_window);
    assert(!g_desktop_left_pressed && !g_desktop_left_dragged && !g_desktop_middle_pressed);
    assert(!ms_dec.win_move_lock && !ms_dec.win_resize_lock && !ms_dec.win_move_pending && !ms_dec.win_resize_pending);
    assert(ms_dec.pending_btn_down == 0 && ms_dec.pending_btn_up == 0 && ms_dec.scroll == 0);
    mouse_inject_report(1, 0, 2, 0); // The USB button level is retained; no new down edge.
    mouse_apply_input(pop());
    assert(applied.back().down == 0 && applied.back().up == 0 && ms_dec.btn == 3);
    empty();
}

int main()
{
    complete_reports_and_key_barrier();
    packet_sizes_and_wheel();
    sources_scaling_and_clamping();
    resync_has_no_synthetic_click();
    std::puts("Actual mouse decode/publish/apply: producer isolation, edges/key order, PS2 packet/wheel, USB merge, scale/clamp, resync PASS");
}
"""


class GraphicsMouseInputTests(unittest.TestCase):
    def test_actual_mouse_adapter_and_producer_isolation(self):
        source = (ROOT / "driver/ps2/mouse.cpp").read_text()
        header = (ROOT / "include/ps2/mouse.h").read_text()
        state = re.search(r"typedef struct\s*\{[\s\S]*?\}\s*mouse_dec;", header)
        kind = re.search(r"typedef enum mouse_type\s*\{[\s\S]*?\}\s*MouseType;", header)
        self.assertIsNotNone(state)
        self.assertIsNotNone(kind)
        functions = [function_source(source, signature) for signature in (
            "static int mouse_scale_delta_locked(", "static int mouse_scale_delta(",
            "static void mouse_update_button_source(", "bool mousedecode(",
            'extern "C" void mouse_inject_report(', "void mouse_apply_input(")]
        with tempfile.TemporaryDirectory(prefix="xj380-graphics-mouse-") as directory:
            work = Path(directory)
            (work / "cpu").mkdir()
            (work / "cpu/lock.h").write_text(LOCK_ADAPTER)
            harness = work / "mouse.cpp"
            harness.write_text("\n".join([PREFIX, state[0], kind[0], DEPENDENCIES, *functions, HARNESS]))
            executable = work / "mouse"
            (work / "graphics").mkdir(parents=True, exist_ok=True)
            (work / "graphics/cadence_policy.h").write_text("#pragma once\n#include <stdint.h>\ninline uint64_t graphics_cadence_policy_identity(){return 0;}\n")
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O2", "-g", "-pthread",
                            "-fno-pie", "-no-pie", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-I" + str(work), "-idirafter", str(ROOT / "include"),
                            str(ROOT / "graphics/raw_input.cpp"), str(harness), "-o", str(executable)],
                           check=True, timeout=60)
            subprocess.run([str(executable)], check=True, timeout=20, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
