"""Exercise the desktop input handoff and native/software cursor transitions."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class InputWorkerTests(unittest.TestCase):
    def run_cpp(self, code):
        with tempfile.TemporaryDirectory(prefix='xj380-input-owner-') as directory:
            work = Path(directory)
            source, binary = work / 'test.cpp', work / 'test'
            source.write_text(code)
            subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
                            '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-I', str(ROOT),
                            '-idirafter', str(ROOT / 'include'), str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': os.environ.get('ASAN_OPTIONS', 'detect_leaks=1'),
                                'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_cursor_epoch_excludes_inflight_old_scene_and_failed_frames(self):
        self.run_cpp(r'''
#include <kmod/gpu/cursor_handoff.h>
#include <cassert>
#include <atomic>
#include <thread>
int main()
{
    gpu::CursorHandoff h;
    h.allow(true);
    h.frame_started();
    h.separate(true); // This full frame already captured the software cursor.
    h.frame_ready(10, true);
    h.presented(10);
    assert(h.has_frame() && !h.visible());
    h.frame_started();
    h.frame_ready(11, false);
    h.presented(11);
    assert(!h.visible());
    h.frame_started();
    h.frame_ready(12, true);
    h.presented(11); assert(!h.visible());
    h.presented(12); assert(h.visible());
    h.allow(false); assert(!h.visible());
    h.separate(false); h.presented(100); assert(!h.visible());
    h.allow(true); h.separate(true); h.presented(100); assert(!h.visible());
    h.frame_started(); h.frame_ready(101, true); h.presented(101); assert(h.visible());

    // Independent input/display tasks repeatedly cross an old completion.
    // Publication never grants visibility until the newly separated frame.
    gpu::CursorHandoff shared;
    shared.allow(true);
    std::atomic<unsigned> phase{0};
    std::thread input([&] {
        for (unsigned i = 0; i < 10000; ++i) {
            while (phase.load(std::memory_order_acquire) != 1) std::this_thread::yield();
            shared.separate(true);
            phase.store(2, std::memory_order_release);
            while (phase.load(std::memory_order_acquire) != 3) std::this_thread::yield();
            assert(!shared.visible());
            phase.store(4, std::memory_order_release);
            while (phase.load(std::memory_order_acquire) != 5) std::this_thread::yield();
            assert(shared.visible()); shared.separate(false); assert(!shared.visible());
            phase.store(0, std::memory_order_release);
        }
    });
    for (unsigned i = 0; i < 10000; ++i) {
        while (phase.load(std::memory_order_acquire)) std::this_thread::yield();
        shared.frame_started(); phase.store(1, std::memory_order_release);
        while (phase.load(std::memory_order_acquire) != 2) std::this_thread::yield();
        shared.frame_ready(2*i+1, true); shared.presented(2*i+1);
        phase.store(3, std::memory_order_release);
        while (phase.load(std::memory_order_acquire) != 4) std::this_thread::yield();
        shared.frame_started(); shared.frame_ready(2*i+2, true); shared.presented(2*i+2);
        phase.store(5, std::memory_order_release);
        while (phase.load(std::memory_order_acquire)) std::this_thread::yield();
    }
    input.join();
}
''')

    def test_runtime_preserves_software_until_device_retirement(self):
        source = (ROOT / 'kmod/graphics/gpu_runtime.cpp').read_text()
        update = function(source, 'void graphics_gpu_cursor_update()')
        self.run_cpp(r'''
#include <kmod/gpu/cursor_handoff.h>
#include <graphics/accel2d.h>
#include <graphics/cursor_observation.h>
#include <cassert>
#include <cstdint>
struct SheetCursorSnapshot { int x, y; unsigned width, height; uint32_t rgba[4096]; };
static bool input_owner = true, snapshot_valid = true, separate_allowed = true, scene_separate;
static unsigned refreshes, updates, stops;
static GraphicsCursorObservation cursor_observation;
static uint64_t cursor_clock = 100;
static uint64_t gpu_now_ns() { return cursor_clock += 10; }
static int sheet;
static int *sht_img = &sheet;
static bool graphics_gpu_is_input_worker() { return input_owner; }
static bool sheet_cursor_snapshot(SheetCursorSnapshot *s) { *s = {}; s->width=s->height=1; return snapshot_valid; }
static bool sheet_set_cursor_separate(bool v) { if (!separate_allowed) return false; scene_separate=v; return true; }
static void refresh_sheet(int *) { ++refreshes; }
static void write_serial_fmt(const char *, ...) {}
struct Backend {
    bool available = true, drawn_visible = false;
    G2DStatus result = G2D_OK, stop_result = G2D_OK;
    bool cursor_available() const { return available; }
    G2DStatus update_cursor(const uint32_t *, unsigned, unsigned, int, int, bool visible) {
        ++updates; drawn_visible=visible; return result;
    }
    G2DStatus stop_cursor() { ++stops; return stop_result; }
};
struct { Backend skylake; bool cursor_separated{}, cursor_failed{}, cursor_announced{}; } state;
gpu::CursorHandoff cursor_handoff;
''' + update + r'''
int main()
{
    input_owner=false; graphics_gpu_cursor_update(); assert(!updates);
    input_owner=true; cursor_handoff.allow(true);
    graphics_gpu_cursor_update(); assert(updates==1 && !scene_separate);
    assert(cursor_observation.attempted && cursor_observation.status == G2D_OK);
    assert(cursor_observation.begin_ns == 110 && cursor_observation.end_ns == 120 && !cursor_observation.visible);
    cursor_handoff.presented(1);
    separate_allowed=false; graphics_gpu_cursor_update(); assert(!scene_separate);
    separate_allowed=true; graphics_gpu_cursor_update(); assert(scene_separate && refreshes==1);
    assert(!state.skylake.drawn_visible);
    cursor_handoff.frame_started(); cursor_handoff.frame_ready(2,true); cursor_handoff.presented(2);
    graphics_gpu_cursor_update(); assert(state.skylake.drawn_visible);
    state.skylake.result=G2D_BUSY; graphics_gpu_cursor_update(); assert(!state.cursor_failed);
    assert(cursor_observation.attempted && cursor_observation.status == G2D_BUSY);
    state.skylake.result=G2D_DEVICE_LOST; graphics_gpu_cursor_update(); assert(state.cursor_failed);
    state.skylake.stop_result=G2D_BUSY; graphics_gpu_cursor_update(); assert(scene_separate && refreshes==1);
    assert(!cursor_observation.attempted && !cursor_observation.begin_ns && !cursor_observation.end_ns);
    state.skylake.stop_result=G2D_OK; separate_allowed=false;
    graphics_gpu_cursor_update(); assert(scene_separate);
    separate_allowed=true; graphics_gpu_cursor_update(); assert(!scene_separate && refreshes==2 && stops==3);
    assert(!cursor_handoff.visible());
}
''')

    def test_worker_creation_and_single_consumer_publication(self):
        source = (ROOT / 'kmod/graphics/graphics.cpp').read_text()
        code = function(source, 'static void graphics_input_worker(void *)')
        code += '\n' + function(source, 'static bool graphics_start_input_worker()')
        self.run_cpp(r'''
#include <atomic>
#include <thread>
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <cstring>
using tcb_t = void *;
static tcb_t graphics_input_task;
static bool graphics_input_detached;
static uint64_t graphics_last_input_ns;
static bool graphics_input_dragging;
static std::atomic<unsigned> calls{0}, cursor_updates{0};
static std::atomic<bool> stop{false};
static bool fail_creation=true;
static std::thread task;
static int input_token;
struct Done {};
static tcb_t get_current_task() { return &input_token; }
static void scheduler_yield() { if (stop.load()) throw Done{}; std::this_thread::yield(); }
static void scheduler_sleep_ns(uint64_t ns) { assert(ns==1000000ULL); scheduler_yield(); }
static uint64_t nanoTime() { return 1000000000ULL; }
static bool graphics_dispatch_input() {
    assert(__atomic_load_n(&graphics_input_detached,__ATOMIC_ACQUIRE));
    ++calls; return false;
}
static void toast_manager_flush() {}
static void service_task_dock() {}
static void graphics_process_pending_mouse() { ++cursor_updates; }
static void try_write_serial_fmt(const char *,...) {}
static void write_serial_string(const char *) {}
static int64_t create_kernel_worker(void *fn, void *argument, const char *name) {
    assert(!std::strcmp(name,"graphics-input") && !argument);
    if (fail_creation) return -12;
    task=std::thread([=] { try { reinterpret_cast<void(*)(void *)>(fn)(argument); } catch (Done &) {} });
    // Simulate immediate child execution before create_kernel_worker returns.
    while (!__atomic_load_n(&graphics_input_task,__ATOMIC_ACQUIRE)) std::this_thread::yield();
    for (unsigned i=0;i<1000;++i) std::this_thread::yield();
    assert(!calls.load());
    return 27;
}
''' + code + r'''
int main()
{
    assert(!graphics_start_input_worker() && !graphics_input_detached && !calls.load());
    fail_creation=false;
    assert(graphics_start_input_worker());
    // The compositor may now remain occupied while input continues independently.
    while (cursor_updates.load()<10000) std::this_thread::yield();
    stop.store(true); task.join();
    assert(calls.load()>=10000 && cursor_updates.load()>=10000);
}
''')


class InputWaitPolicyTests(unittest.TestCase):
    run_cpp = InputWorkerTests.run_cpp
    def test_drained_pointer_sleeps_and_drag_keeps_its_runnable_burst(self):
        source = (ROOT / 'kmod/graphics/graphics.cpp').read_text()
        worker = function(source, 'static void graphics_input_worker(void *)')
        self.run_cpp(r'''
#include <cassert>
#include <initializer_list>
#include <cstdint>
using tcb_t = void *;
static int token;
static tcb_t graphics_input_task;
static bool graphics_input_detached = true, backlog;
static uint64_t clock_ns = 1000000000, graphics_last_input_ns;
static bool graphics_input_dragging;
static unsigned dispatches, cursors;
struct Wait { bool sleeping; };
static tcb_t get_current_task() { return &token; }
static uint64_t nanoTime() { return clock_ns; }
static bool graphics_dispatch_input() { ++dispatches; return backlog; }
static void toast_manager_flush() {}
static void service_task_dock() {}
static void graphics_process_pending_mouse() { ++cursors; }
static void scheduler_yield() { throw Wait{false}; }
static void scheduler_sleep_ns(uint64_t ns) { assert(ns == 1000000); throw Wait{true}; }
''' + worker + r'''
int main()
{
    for (bool queued : {false, true})
        for (unsigned gesture = 0; gesture < 3; ++gesture)
            for (uint64_t age : {0ULL, 49999999ULL, 50000000ULL, 100000000ULL})
            {
                backlog = queued;
                graphics_input_dragging = gesture != 0;
                graphics_last_input_ns = clock_ns - age;
                dispatches = cursors = 0;
                try { graphics_input_worker(nullptr); assert(false); }
                catch (Wait result)
                {
                    assert(dispatches == 1 && cursors == 1);
                    assert(result.sleeping == !(queued || (gesture && age < 50000000)));
                }
            }
    backlog = false; graphics_input_dragging = true;
    for (uint64_t last : {0ULL, clock_ns + 1ULL})
    {
        graphics_last_input_ns = last;
        try { graphics_input_worker(nullptr); assert(false); }
        catch (Wait result) { assert(result.sleeping); }
    }
}
''')


if __name__ == '__main__':
    unittest.main()
