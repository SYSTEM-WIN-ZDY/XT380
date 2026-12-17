"""Exercise the production graphics worker's raw-input dispatch and focus binding."""

from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class GraphicsInputDispatchTests(unittest.TestCase):
    def test_ordered_focus_security_and_resync(self):
        source = (ROOT / "kmod/graphics/graphics.cpp").read_text()
        def extract(signature):
            start = source.index(signature)
            opening = source.index("{", start)
            depth = 1
            end = opening + 1
            while depth:
                depth += (source[end] == "{") - (source[end] == "}")
                end += 1
            return source[start:end]

        dispatch = extract("static bool graphics_traced_input_pop(GraphicsRawInput *event)") + '\n'
        dispatch += extract("static void graphics_update_wayland_focus(") + "\n"
        dispatch += extract("static bool graphics_dispatch_input()")
        poll_wait = extract("static void graphics_worker_poll_wait(")
        pending_mouse = extract("static void graphics_process_pending_mouse()")
        window_present = extract("static bool graphics_window_present(const char *path)")
        with tempfile.TemporaryDirectory(prefix="xj380-graphics-dispatch-") as directory:
            work = Path(directory)
            (work / "include/graphics").mkdir(parents=True)
            (work / "include/graphics/raw_input.h").symlink_to(ROOT / "include/graphics/raw_input.h")
            (work / "include/graphics/input_timing.h").symlink_to(ROOT / "include/graphics/input_timing.h")
            (work / "include/graphics/input_trace.h").symlink_to(ROOT / "include/graphics/input_trace.h")
            (work / "include/graphics/cursor_observation.h").symlink_to(ROOT / "include/graphics/cursor_observation.h")
            (work / "include/cpu").mkdir()
            (work / "include/cpu/lock.h").write_text("""#pragma once
#include <mutex>
#include <cassert>
inline unsigned mock_spin_depth;
inline bool mock_irq_enabled = true;
struct spin_t { std::mutex gate; };
#define SPIN_INIT {}
inline void spin_lock(spin_t *lock)
{
    assert(!mock_spin_depth && mock_irq_enabled);
    lock->gate.lock();
    ++mock_spin_depth;
    mock_irq_enabled = false;
}
inline void spin_unlock(spin_t *lock)
{
    assert(mock_spin_depth == 1 && !mock_irq_enabled);
    --mock_spin_depth;
    mock_irq_enabled = true;
    lock->gate.unlock();
}
""")
            harness = work / "dispatch.cpp"
            harness.write_text(r'''#include <graphics/raw_input.h>
#include <graphics/input_timing.h>
#include <graphics/input_trace.h>
#include <cpu/lock.h>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
#include <string>
static unsigned lifetime_depth, gesture_reads;
struct GestureFlag
{
    bool value = false;
    operator bool() const { assert(lifetime_depth == 1); ++gesture_reads; return value; }
};
using SHEET = void;
struct MouseState {
    int btn; SHEET *sht_now; bool need_flush, win_move_pending, win_resize_pending;
    GestureFlag win_move_lock, win_resize_lock;
} ms_dec {};
struct Delivery { uint64_t value, sheet; };
static std::vector<Delivery> attempts, delivered;
static std::vector<std::string> trace;
static uint8_t buttons[2];
static bool permission_active, permission_transition;
static unsigned ime_resets, ime_polls, button_edges, resyncs, shortcut_services;
static unsigned scheduler_depth, sleeps, yields;
static bool graphics_input_detached, graphics_input_dragging;
static gpu::InputTiming input_timing;
static gpu::InputTrace input_trace;
static uint64_t cursor_input_ns, display_service_max_ns;
static void graphics_report_input_timing() {}
static uint64_t graphics_last_input_ns, mock_now_ns = 1000000000ULL;
uint64_t nanoTime() { assert(!mock_spin_depth); return mock_now_ns; }
static bool cpu_recording_pending, gpu_pending, virgl_active;
static uint64_t last_sleep_ns;
static bool sheet_cpu_work_pending() { return cpu_recording_pending; }
static bool sheet_gpu_work_pending() { return gpu_pending; }
static bool graphics_gpu_virgl_active() { return virgl_active; }
static bool interrupts_enabled = true;
static bool full_scene_observed;
static void graphics_gpu_service(bool full_scene_pending)
{
    assert(!lifetime_depth && !scheduler_depth && interrupts_enabled && !mock_spin_depth && mock_irq_enabled);
    full_scene_observed = full_scene_pending;
}
static void graphics_perf_service()
{
    assert(!lifetime_depth && !scheduler_depth && interrupts_enabled && !mock_spin_depth && mock_irq_enabled);
}
static void scheduler_yield()
{
    assert(!lifetime_depth && !scheduler_depth && interrupts_enabled && !mock_spin_depth && mock_irq_enabled);
    ++yields;
}
static void scheduler_sleep_ns(uint64_t nanoseconds)
{
    assert(!lifetime_depth && !scheduler_depth && interrupts_enabled && !mock_spin_depth &&
           mock_irq_enabled && (nanoseconds == 1000000ULL || nanoseconds == 100000ULL));
    last_sleep_ns = nanoseconds;
    ++sleeps;
}
struct WindowLifetimeGuard
{
    WindowLifetimeGuard() { ++lifetime_depth; }
    ~WindowLifetimeGuard() { assert(lifetime_depth == 1); --lifetime_depth; }
};
static uint64_t sheet() { return reinterpret_cast<uintptr_t>(ms_dec.sht_now); }
static void focus(uint64_t id) { ms_dec.sht_now = reinterpret_cast<void *>(static_cast<uintptr_t>(id)); }
static void graphics_permissions_poll()
{
    assert(lifetime_depth == 0);
    if (permission_transition) { graphics_input_reset(); permission_transition = false; }
}
static bool graphics_permissions_active() { return permission_active; }
static void keyboard_service_global_shortcuts() { assert(lifetime_depth == 0); ++shortcut_services; }
static unsigned char get_keyboard_input() { return 0; }
static void ime_reset_input() { assert(lifetime_depth == 1); ++ime_resets; }
static void reset_task_dock_pointer() { assert(lifetime_depth == 1); }
static void graphics_ime_poll() { assert(lifetime_depth == 0); ++ime_polls; }
static bool try_write_serial_fmt(const char *, ...) { return true; }

// Hit testing and UI effects are dependencies of the worker, not part of this
// test. A mouse x value names its resolved sheet; modal UI consumes its clicks.
static void mouse_apply_input(const GraphicsRawInput &event)
{
    assert(lifetime_depth == 1);
    if (event.kind == GraphicsRawInputKind::Resync)
    {
        ++resyncs;
        buttons[0] = event.source_buttons[0]; buttons[1] = event.source_buttons[1];
        ms_dec.btn = buttons[0] | buttons[1];
        trace.push_back("resync");
        return;
    }
    const auto before = ms_dec.btn;
    buttons[event.source] = event.buttons;
    ms_dec.btn = buttons[0] | buttons[1];
    if (before != ms_dec.btn) ++button_edges;
    if (event.kind == GraphicsRawInputKind::AbsoluteMouse && event.buttons && !permission_active)
        focus(event.absolute_x);
    else if (event.dx && ms_dec.btn && !permission_active)
        focus(event.dx);
    trace.push_back("mouse:" + std::to_string(sheet()));
}

// Match the real IME's stale-window gate. Record every worker submission so
// rejection cannot be mistaken for a silently retargeted delivery.
static void graphics_ime_dispatch_key(const ImeRawKey &key)
{
    assert(lifetime_depth == 1);
    attempts.push_back({key.value, key.sheet});
    if (!permission_active && key.sheet == sheet())
    {
        delivered.push_back({key.value, key.sheet});
        trace.push_back("key:" + std::to_string(key.value) + ":" + std::to_string(key.sheet));
    }
}
static unsigned pending_mouse_calls, independent_cursor_updates;
static int *sht_img;
static void graphics_gpu_cursor_update() { assert(lifetime_depth == 0); ++independent_cursor_updates; }
static GraphicsCursorObservation graphics_gpu_cursor_observation() { return {}; }
static void flush_mouse_cursor_frame_if_due(int *) { assert(lifetime_depth == 0); }
static void process_mouse_info() { assert(lifetime_depth == 1); ++pending_mouse_calls; }
enum { MSG_KEYUP = 9, MSG_KEYDOWN, MSG_WAYLAND_FOCUS = 21, MSG_WAYLAND_KEYDOWN, MSG_WAYLAND_KEYUP };
struct WINDOWLS {
    bool wayland_input, wayland_keyboard_focused;
    SHEET *w_sheet;
    void *WinMPf, *w_task;
    WINDOWLS *next;
};
static struct Manager { WINDOWLS *start; } manager;
static Manager *xwmii = &manager;
static WINDOWLS *sht_found_win(Manager *owner, int *, SHEET *sheet)
{
    assert(lifetime_depth == 1);
    for (auto *w = owner->start; w; w = w->next) if (w->w_sheet == sheet) return w;
    return nullptr;
}
static bool window_lifetime_try_lock() { assert(!lifetime_depth); ++lifetime_depth; return true; }
static void window_lifetime_unlock() { assert(lifetime_depth == 1); --lifetime_depth; }
struct WaylandEvent { uint64_t type, high, low; void *recipient; };
static std::vector<WaylandEvent> wayland;
static unsigned filtered_keys;
static bool graphics_ime_filter_wayland_key(WINDOWLS *window, const ImeRawKey &key)
{
    assert(lifetime_depth == 1 && window->w_sheet == ms_dec.sht_now && key.sheet == uint64_t(window->w_sheet));
    if (key.value != 'p') return false;
    ++filtered_keys;
    return true;
}
static void do_message_unfiltered(uint64_t type, uint64_t high, uint64_t low, void *callback, void *)
{
    assert(lifetime_depth == 1);
    wayland.push_back({type, high, low, callback});
}
static unsigned presence_queries;
static void *find_window_by_exe_path(Manager *owner, const char *path)
{
    assert(lifetime_depth == 1 && owner == xwmii);
    ++presence_queries;
    assert(std::string(path) == "present" || std::string(path) == "missing");
    return std::string(path) == "present" ? owner : nullptr;
}
static bool graphics_gpu_is_worker() { return true; }
static void graphics_report_input_trace() {}
''' + dispatch + poll_wait + pending_mouse + window_present + r'''
static void reset(uint64_t initial)
{
    permission_active = false; permission_transition = false;
    graphics_input_publish_mouse(0, 0, 0, 0, 0, initial);
    graphics_input_publish_mouse(0, 0, 0, 0, 1, initial);
    graphics_input_reset();
    focus(initial);
    graphics_dispatch_input();
    attempts.clear(); delivered.clear(); trace.clear();
}
static void key(uint64_t value, uint64_t captured)
{
    graphics_input_publish_key({1, value, captured, 0});
}
static void click(uint64_t target, uint64_t captured)
{
    graphics_input_publish_mouse(target, 0, 1, 0, 0, captured);
    graphics_input_publish_mouse(0, 0, 0, 0, 0, captured);
}
static void absolute_click(uint64_t target, uint64_t captured)
{
    graphics_input_publish_absolute_mouse(target, 0, 1, 0, captured);
    graphics_input_publish_absolute_mouse(target, 0, 0, 0, captured);
}
int main()
{
    // Each ordered event refreshes the input-owner sample while protected.
    // Move, resize, and button release must select the next wait independently;
    // an empty queue must not read another owner's mutable window fields.
    for (unsigned gesture = 0; gesture < 3; ++gesture)
    {
        reset(10);
        ms_dec.win_move_lock.value = gesture == 1;
        ms_dec.win_resize_lock.value = gesture == 2;
        graphics_input_publish_mouse(1, 0, 0, 0, 0, 10);
        gesture_reads = 0;
        graphics_dispatch_input();
        assert(graphics_input_dragging == (gesture != 0) && gesture_reads);
        gesture_reads = 0;
        graphics_dispatch_input();
        assert(graphics_input_dragging == (gesture != 0) && gesture_reads == 0);
        ms_dec.win_move_lock.value = ms_dec.win_resize_lock.value = false;
        graphics_input_publish_mouse(0, 0, 0, 0, 0, 10);
        graphics_dispatch_input();
        assert(!graphics_input_dragging);
    }
    reset(10);
    click(20, 10); key('a', 10); click(30, 10); key('b', 10);
    graphics_dispatch_input();
    assert(delivered.size() == 2 && delivered[0].sheet == 20 && delivered[1].sheet == 30);
    assert(delivered[0].value == 'a' && delivered[1].value == 'b');

    // Absolute guest-tools pointer reports use the same ordered focus path.
    reset(10);
    absolute_click(20, 10); key('a', 10); graphics_dispatch_input();
    assert(delivered.size() == 1 && delivered[0].value == 'a' && delivered[0].sheet == 20);

    reset(10);
    key('c', 10); click(20, 10); key('d', 10);
    graphics_dispatch_input();
    assert(delivered.size() == 2 && delivered[0].sheet == 10 && delivered[1].sheet == 20);
    assert(trace.front() == "key:99:10"); // A later click cannot overtake an earlier key.

    // Desktop is a real focus sheet. Keys after its click must not reach the
    // formerly active editor, including a queued click back into an app.
    constexpr uint64_t desktop = 40;
    reset(10);
    click(desktop, 10); key('x', 10); click(20, 10); key('y', 10);
    graphics_dispatch_input();
    assert(delivered.size() == 2 && delivered[0].sheet == desktop && delivered[1].sheet == 20);
    assert(delivered[0].value == 'x' && delivered[1].value == 'y');

    reset(10);
    click(20, 10); graphics_dispatch_input();
    key('e', 10); focus(30); // An unrelated activation is not the earlier pointer transition.
    graphics_dispatch_input();
    assert(delivered.empty() && attempts.size() == 1 && attempts[0].sheet == 10);
    key('f', 30); graphics_dispatch_input();
    assert(delivered.size() == 1 && delivered[0].sheet == 30);

    reset(10);
    click(20, 10); graphics_dispatch_input();
    const unsigned old_resyncs = resyncs;
    graphics_input_publish_mouse(0, 0, 1, 0, 0, 10);
    graphics_input_reset(); key('g', 10);
    const unsigned old_edges = button_edges;
    graphics_dispatch_input();
    assert(resyncs == old_resyncs + 1 && button_edges == old_edges && ms_dec.btn == 1);
    assert(delivered.empty() && attempts.size() == 1 && attempts[0].sheet == 10);
    assert(sheet() == 20); // Resync updates levels without creating a focus-changing click.

    reset(10);
    const unsigned before_ime = ime_polls;
    const unsigned before_shortcuts = shortcut_services;
    click(20, 10); key('h', 10);
    permission_active = permission_transition = true;
    graphics_dispatch_input();
    assert(delivered.empty() && attempts.empty() && sheet() == 10 && ime_polls == before_ime);
    assert(shortcut_services == before_shortcuts);
    click(20, 10); key('i', 10); graphics_dispatch_input();
    assert(delivered.empty() && attempts.empty() && sheet() == 10 && ime_polls == before_ime);
    assert(shortcut_services == before_shortcuts);
    key('j', 10);
    permission_active = false; permission_transition = true;
    graphics_dispatch_input();
    assert(delivered.empty() && attempts.empty());
    assert(shortcut_services == before_shortcuts + 1);
    key('k', 10); graphics_dispatch_input();
    assert(delivered.size() == 1 && delivered[0].value == 'k');

    reset(10);
    graphics_input_publish_mouse(20, 0, 1, 0, 0, 10);
    graphics_input_publish_mouse(0, 0, 1, 0, 1, 10); // Same aggregate level, no new pointer epoch.
    key('l', 10);
    graphics_input_publish_mouse(0, 0, 0, 0, 0, 10);
    graphics_input_publish_mouse(0, 0, 0, 0, 1, 10);
    key('m', 10); graphics_dispatch_input();
    assert(delivered.size() == 2 && delivered[0].sheet == 20 && delivered[1].sheet == 20);
    graphics_process_pending_mouse(); assert(pending_mouse_calls == 0 && lifetime_depth == 0);
    ms_dec.need_flush = true;
    graphics_process_pending_mouse(); assert(pending_mouse_calls == 1 && lifetime_depth == 0);
    ms_dec.need_flush = false; ms_dec.win_move_pending = true;
    graphics_process_pending_mouse(); assert(pending_mouse_calls == 2 && lifetime_depth == 0);
    ms_dec.win_move_pending = false; ms_dec.win_resize_pending = true;
    graphics_process_pending_mouse(); assert(pending_mouse_calls == 3 && lifetime_depth == 0);
    assert(independent_cursor_updates == 4);
    assert(graphics_window_present("present"));
    assert(presence_queries == 1 && lifetime_depth == 0);
    assert(!graphics_window_present("missing"));
    assert(presence_queries == 2 && lifetime_depth == 0);
    // Full batches retain all ordered input and immediately continue; a
    // drained batch is the only point at which this worker may sleep.
    reset(10);
    for (unsigned index = 0; index < 130; ++index) key(1000 + index, 10);
    bool full = graphics_dispatch_input();
    assert(full && delivered.size() == 64 && delivered.back().value == 1063);
    graphics_worker_poll_wait(full);
    assert(yields == 1 && sleeps == 0);
    full = graphics_dispatch_input();
    assert(full && delivered.size() == 128 && delivered.back().value == 1127);
    graphics_worker_poll_wait(full);
    assert(yields == 2 && sleeps == 0);
    full = graphics_dispatch_input();
    assert(!full && delivered.size() == 130 && delivered.back().value == 1129);
    graphics_worker_poll_wait(full);
    assert(yields == 3 && sleeps == 0 && !lifetime_depth);
    for (unsigned index = 0; index < 130; ++index) assert(delivered[index].value == 1000 + index);
    assert(!graphics_dispatch_input());
    const auto last_input = graphics_last_input_ns;
    mock_now_ns += 49999999ULL;
    graphics_worker_poll_wait(false);
    assert(yields == 4 && sleeps == 0 && graphics_last_input_ns == last_input);
    ++mock_now_ns;
    graphics_worker_poll_wait(false);
    assert(yields == 4 && sleeps == 1); // Empty polling cannot extend the burst.
    mock_now_ns = last_input - 1;
    graphics_worker_poll_wait(false);
    assert(sleeps == 2); // A backward clock must not keep an idle worker runnable.
    mock_now_ns = last_input + 50000000ULL;
    cpu_recording_pending = true;
    graphics_worker_poll_wait(false, true);
    assert(yields == 5 && sleeps == 2 && !lifetime_depth && full_scene_observed);
    cpu_recording_pending = false;
    // Poll only in-flight VirGL frames when input has a separate owner.
    graphics_input_detached = gpu_pending = virgl_active = true;
    graphics_worker_poll_wait(false);
    assert(sleeps == 3 && last_sleep_ns == 100000ULL);
    mock_now_ns = last_input + 1;
    graphics_worker_poll_wait(false);
    assert(sleeps == 4 && last_sleep_ns == 100000ULL);
    graphics_worker_poll_wait(true);
    cpu_recording_pending = true;
    graphics_worker_poll_wait(false);
    cpu_recording_pending = false;
    graphics_input_detached = false;
    graphics_worker_poll_wait(false);
    graphics_input_detached = true;
    virgl_active = false;
    graphics_worker_poll_wait(false);
    assert(yields == 9 && sleeps == 4);
    mock_now_ns = last_input + 50000000ULL;
    graphics_worker_poll_wait(false);
    assert(sleeps == 5 && last_sleep_ns == 1000000ULL);
    virgl_active = true;
    gpu_pending = false;
    graphics_worker_poll_wait(false);
    assert(sleeps == 6 && last_sleep_ns == 1000000ULL);
    graphics_input_detached = virgl_active = false;
    reset(10);
    int first_owner, second_owner;
    WINDOWLS last{true, false, reinterpret_cast<void *>(20), &second_owner, nullptr, nullptr};
    WINDOWLS first{true, false, reinterpret_cast<void *>(10), &first_owner, nullptr, &last};
    manager.start = &first;
    graphics_dispatch_input();
    assert(wayland.size() == 1 && wayland[0].type == MSG_WAYLAND_FOCUS && wayland[0].high == 1);
    wayland.clear();
    click(20, 10);
    graphics_input_publish_key({MSG_KEYDOWN, 0, 10, 4, 15});
    graphics_input_publish_key({MSG_KEYUP, 0, 10, 4, 15});
    graphics_dispatch_input();
    assert(attempts.empty() && wayland.size() == 4);
    assert(wayland[0].type == MSG_WAYLAND_FOCUS && !wayland[0].high && wayland[0].recipient == &first_owner);
    assert(wayland[1].type == MSG_WAYLAND_FOCUS && wayland[1].high && wayland[1].recipient == &second_owner);
    assert(wayland[2].type == MSG_WAYLAND_KEYDOWN && wayland[2].high == 15 && wayland[2].low == 4);
    assert(wayland[3].type == MSG_WAYLAND_KEYUP && wayland[3].recipient == &second_owner);
    wayland.clear();
    graphics_input_publish_key({MSG_KEYDOWN, 'p', 20, 0, 25});
    graphics_input_publish_key({MSG_KEYUP, 'p', 20, 0, 25});
    graphics_dispatch_input();
    assert(filtered_keys == 2 && wayland.empty() && attempts.empty());
    graphics_input_publish_key({MSG_KEYDOWN, 'g', 10, 0, 34});
    permission_active = permission_transition = true;
    graphics_dispatch_input();
    assert(wayland.size() == 1 && wayland[0].type == MSG_WAYLAND_FOCUS && !wayland[0].high);
    assert(!first.wayland_keyboard_focused && !last.wayland_keyboard_focused);
    std::puts("Ordered keyboard dispatch, Wayland focus and key edges, modal isolation and idle/backlog polling PASS");
}
''')
            executable = work / "dispatch"
            (work / "include/graphics").mkdir(parents=True, exist_ok=True)
            (work / "include/graphics/cadence_policy.h").write_text("#pragma once\n#include <stdint.h>\ninline uint64_t graphics_cadence_policy_identity(){return 0;}\n")
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-pthread",
                            "-fno-pie", "-no-pie", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-I" + str(work / "include"), str(harness), str(ROOT / "graphics/raw_input.cpp"),
                            "-o", str(executable)], check=True, timeout=45)
            subprocess.run([str(executable)], check=True, timeout=15, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
