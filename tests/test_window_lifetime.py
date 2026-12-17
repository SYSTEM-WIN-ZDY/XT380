"""Exercise the production window lifetime gate across nested GUI calls and exit."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class WindowLifetimeTests(unittest.TestCase):
    def test_alt_tab_does_not_retain_a_deleted_window(self):
        source = (ROOT / "graphics/window/windowm.cpp").read_text()
        deletion = function(source, "void delete_window(")
        self.assertLess(deletion.index("begin_window_creation()"), deletion.index("alt_tab_forget_window(windowls)"))
        self.assertLess(deletion.index("alt_tab_forget_window(windowls)"), deletion.index("free((void *)(windowls))"))
        forget = function(source, "static void alt_tab_forget_window(WINDOWLS *window)\n{")
        program = r'''
#include <cassert>
struct WINDOWLS { int unused; };
struct SHEET_INFO {};
static SHEET_INFO *sht_img;
static struct { WINDOWLS *items[4]; int count; } g_alt_tab;
static unsigned closes;
static void alt_tab_close_preview(SHEET_INFO *)
{
    ++closes;
    g_alt_tab = {};
}
''' + forget + r'''
int main()
{
    WINDOWLS *closing = new WINDOWLS;
    WINDOWLS other;
    g_alt_tab.items[0] = &other;
    g_alt_tab.items[1] = closing;
    g_alt_tab.count = 2;
    // A stale reference is compared as an identity, never dereferenced.
    delete closing;
    alt_tab_forget_window(closing);
    assert(closes == 1 && !g_alt_tab.count && !g_alt_tab.items[0]);
    alt_tab_forget_window(&other);
    assert(closes == 1);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-window-preview-") as directory:
            work = Path(directory)
            harness = work / "preview.cpp"
            harness.write_text(program)
            binary = work / "preview"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", str(harness), "-o", str(binary)],
                           check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_nested_calls_waiters_and_quiescent_exit(self):
        source = (ROOT / "graphics/window/windowm.cpp").read_text()
        body = "\n".join(function(source, marker) for marker in (
            "static bool window_owner_is_reclaimable_locked()",
            "static void release_window_creation_state_locked()",
            "static void clear_window_creation_state(WINDOWLS **windowls)\n{",
            "static void begin_window_creation()\n{",
            "void abort_window_creation_for_process(pcb_t process)",
            "void window_lifetime_lock()",
            "bool window_lifetime_try_lock()",
            "bool window_transaction_active()",
            "void window_lifetime_unlock()",
        ))
        header = (ROOT / "include/graphics/window/window.h").read_text()
        guard_start = header.index("class WindowLifetimeGuard")
        guard = header[guard_start:header.index("\n};", guard_start) + 3]
        program = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <functional>
#include <type_traits>
struct Process { char name[32]; unsigned pid; };
using pcb_t = Process *;
enum Status { RUNNING, DEATH, OUT };
struct Task { char name[32]; unsigned tid; Status status; pcb_t parent_group; bool referenced; };
using tcb_t = Task *;
struct WINDOWLS {};
struct spin_t { bool held; };
static unsigned spin_depth, logs, yields, reference_scans, clock_reads;
static bool irq_enabled = true;
static spin_t window_create_state_lock;
static bool window_create_lock, WindowIsCreating;
static tcb_t window_create_owner, current;
static uint64_t window_create_started_ns, clock_ns;
static size_t window_create_depth;
static std::function<void()> yield_action;
static void spin_lock(spin_t *lock)
{
    assert(!lock->held && irq_enabled);
    irq_enabled = false;
    lock->held = true;
    ++spin_depth;
}
static void spin_unlock(spin_t *lock)
{
    assert(lock->held && !irq_enabled);
    lock->held = false;
    --spin_depth;
    irq_enabled = true;
}
static tcb_t get_current_task() { return current; }
static uint64_t nanoTime()
{
    // The production clock is HPET MMIO: no clock read belongs inside this
    // metadata spin lock, including recursive release and owner recovery.
    assert(!spin_depth && irq_enabled);
    ++clock_reads;
    return clock_ns;
}
static bool scheduler_task_referenced(tcb_t owner)
{
    assert(window_create_state_lock.held);
    ++reference_scans;
    return owner->referenced;
}
static bool try_write_serial_fmt(const char *, ...)
{
    // Queue publication is bounded, but still belongs outside the window
    // metadata spin lock with its caller IRQ state restored.
    assert(!spin_depth);
    ++logs;
    return true;
}
static void scheduler_yield()
{
    assert(!spin_depth && yield_action);
    ++yields;
    yield_action();
}
''' + body + "\n" + guard + r'''
static Process process = {"owner-process", 10}, other = {"waiter-process", 20};
static Task owner = {"owner", 1, RUNNING, &process, false};
static Task waiter = {"waiter", 2, RUNNING, &other, false};

static void reset()
{
    assert(!spin_depth && irq_enabled && !window_create_lock && !window_create_depth);
    owner.status = waiter.status = RUNNING;
    owner.referenced = waiter.referenced = false;
    current = &owner;
    clock_ns = 1;
    logs = yields = reference_scans = clock_reads = 0;
    yield_action = {};
}

static void early_return()
{
    WindowLifetimeGuard outer;
    assert(window_create_depth == 1 && window_create_owner == &owner);
    {
        WindowLifetimeGuard inner;
        assert(window_create_depth == 2);
        return;
    }
}

int main()
{
    static_assert(!std::is_copy_constructible<WindowLifetimeGuard>::value, "a guard owns one release");
    reset();
    {
        WindowLifetimeGuard outer;
        uint64_t began = window_create_started_ns;
        clock_ns += 101000000;
        {
            WindowLifetimeGuard inner;
            assert(window_create_depth == 2 && window_create_started_ns == began);
        }
        assert(window_create_depth == 1 && window_create_lock && window_transaction_active() && !logs);
        current = &waiter;
        window_lifetime_unlock();
        assert(window_create_owner == &owner && window_create_depth == 1);
        current = &owner;
    }
    assert(!window_create_lock && !window_transaction_active() && !window_create_depth && logs == 1);
    assert(clock_reads >= 5 && irq_enabled);
    reset();
    assert(window_lifetime_try_lock() && window_transaction_active());
    const uint64_t first_acquired = window_create_started_ns;
    clock_ns += 100;
    assert(window_lifetime_try_lock() && window_create_depth == 2);
    assert(window_create_started_ns == first_acquired);
    current = &waiter;
    for (unsigned i = 0; i < 100; ++i) assert(!window_lifetime_try_lock());
    assert(window_create_depth == 2 && window_create_owner == &owner && !yields && !logs);
    owner.status = DEATH; owner.referenced = true;
    assert(!window_lifetime_try_lock()); // Terminal owner still executing on a CPU.
    assert(window_create_owner == &owner && window_create_depth == 2);
    owner.referenced = false;
    assert(window_lifetime_try_lock());
    assert(window_create_owner == &waiter && window_create_depth == 1 && !yields);
    window_lifetime_unlock();
    reset();
    early_return();
    assert(!window_create_lock && !window_create_depth);
    {
        WindowLifetimeGuard disabled(false);
        assert(!window_create_lock);
    }

    // A second thread cannot enter after only the nested helper returns.
    reset();
    window_lifetime_lock();
    window_lifetime_lock();
    window_lifetime_unlock();
    current = &waiter;
    yield_action = [] {
        assert(window_create_owner == &owner && window_create_depth == 1);
        current = &owner;
        window_lifetime_unlock();
        current = &waiter;
    };
    window_lifetime_lock();
    assert(yields == 1 && window_create_owner == &waiter && window_create_depth == 1);
    window_lifetime_unlock();

    // Terminal status alone does not prove a foreign CPU left the owner stack.
    reset();
    window_lifetime_lock();
    window_lifetime_lock();
    owner.status = DEATH;
    owner.referenced = true;
    current = &waiter;
    unsigned waiting = 0;
    yield_action = [&] {
        assert(window_create_owner == &owner && window_create_depth == 2);
        if (++waiting == 1) clock_ns += 101000000;
        else owner.referenced = false;
    };
    window_lifetime_lock();
    assert(waiting == 2 && reference_scans >= 3 && logs == 2);
    assert(window_create_owner == &waiter && window_create_depth == 1);
    window_lifetime_unlock();

    // The quiescent process-exit hook drops every abandoned nested acquisition
    // before the PCB/TCB is freed, but cannot release an executing owner.
    reset();
    window_lifetime_lock();
    window_lifetime_lock();
    owner.status = OUT;
    owner.referenced = true;
    current = &waiter;
    abort_window_creation_for_process(&other);
    abort_window_creation_for_process(&process);
    assert(window_create_owner == &owner && window_create_depth == 2);
    owner.referenced = false;
    abort_window_creation_for_process(&process);
    assert(!window_create_lock && !WindowIsCreating && !window_create_depth && logs == 1);
    window_lifetime_lock();
    assert(window_create_owner == &waiter);
    window_lifetime_unlock();
    assert(!spin_depth);
    puts("window lifetime: nested calls, early return, waiter exclusion and quiescent exit passed");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-window-lifetime-") as directory:
            work = Path(directory)
            harness = work / "lifetime.cpp"
            harness.write_text(program)
            binary = work / "lifetime"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", str(harness), "-o", str(binary)],
                           check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
