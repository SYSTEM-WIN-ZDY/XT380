"""Exercise the production graphics raw-input queue with a hosted IRQ lock adapter."""

from pathlib import Path
import os
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]

LOCK_ADAPTER = r"""
#pragma once
#include <mutex>
inline thread_local bool test_irqs_enabled = true;
inline thread_local unsigned test_spin_depth;
struct spin_t { std::mutex mutex; bool saved_irqs; };
#define SPIN_INIT {}
inline void spin_lock(spin_t *lock)
{
    const bool previous = test_irqs_enabled;
    test_irqs_enabled = false;
    lock->mutex.lock();
    ++test_spin_depth;
    lock->saved_irqs = previous;
}
inline void spin_unlock(spin_t *lock)
{
    const bool previous = lock->saved_irqs;
    --test_spin_depth;
    lock->mutex.unlock();
    test_irqs_enabled = previous;
}
"""

HARNESS = r"""
#include <graphics/raw_input.h>
#include <cpu/lock.h>
#include <atomic>
#include <cassert>
#include <climits>
#include <cstdio>
#include <thread>

static std::atomic<uint64_t> captured_ns {1000000000ULL};
uint64_t nanoTime()
{
    assert(!test_spin_depth);
    return captured_ns.load();
}

static GraphicsRawInput pop()
{
    GraphicsRawInput event {};
    assert(graphics_input_pop(&event));
    assert(test_irqs_enabled);
    return event;
}

static void empty()
{
    GraphicsRawInput event {};
    assert(!graphics_input_pop(&event));
    assert(!graphics_input_pop(nullptr));
}

static uint64_t fresh()
{
    graphics_input_publish_mouse(0, 0, 0, 0, 0, 0);
    graphics_input_publish_mouse(0, 0, 0, 0, 1, 0);
    graphics_input_reset();
    const auto event = pop();
    assert(event.kind == GraphicsRawInputKind::Resync);
    assert(event.buttons == 0 && event.source_buttons[0] == 0 && event.source_buttons[1] == 0);
    assert(event.dx == 0 && event.dy == 0 && event.wheel == 0);
    empty();
    graphics_input_take_overflow();
    return event.pointer_epoch;
}

static void key(uint64_t value, uint64_t sheet = 0xa)
{
    const ImeRawKey event {101, value, sheet, 7};
    graphics_input_publish_key(event);
}

static void ordering_and_epochs()
{
    const auto epoch = fresh();
    key(11);
    graphics_input_publish_mouse(-1000, 1, 1, 0, 0, 0xa);
    key(12);
    graphics_input_publish_mouse(1, 0, 0, 0, 0, 0xa);
    key(13);
    const auto before = pop(), down = pop(), between = pop(), up = pop(), after = pop();
    assert(before.kind == GraphicsRawInputKind::Key && before.key.value == 11 && before.pointer_epoch == epoch);
    assert(down.kind == GraphicsRawInputKind::Mouse && down.dx == -1000 && down.dy == 1);
    assert(down.buttons == 1 && down.source == 0 && down.captured_sheet == 0xa);
    assert(down.pointer_epoch == epoch + 1 && down.source_buttons[0] == 1);
    assert(between.kind == GraphicsRawInputKind::Key && between.key.value == 12);
    assert(between.pointer_epoch == down.pointer_epoch && between.captured_sheet == between.key.sheet);
    assert(up.kind == GraphicsRawInputKind::Mouse && up.dx == 1 && up.pointer_epoch == epoch + 2);
    assert(after.kind == GraphicsRawInputKind::Key && after.key.value == 13 && after.pointer_epoch == up.pointer_epoch);
    assert(before.sequence < down.sequence && down.sequence < between.sequence &&
           between.sequence < up.sequence && up.sequence < after.sequence);
    empty();

    // Reports cannot be coalesced: -1000 then +1 differs from -999 after clamping.
    fresh();
    graphics_input_publish_mouse(-1000, 0, 0, 0, 0, 0xb);
    graphics_input_publish_mouse(1, 0, 0, 0, 0, 0xb);
    assert(pop().dx == -1000);
    assert(pop().dx == 1);
    graphics_input_publish_mouse(INT_MIN, INT_MAX, 0, INT_MIN, 1, 0xc);
    const auto extremes = pop();
    assert(extremes.dx == INT_MIN && extremes.dy == INT_MAX && extremes.wheel == INT_MIN);
    assert(extremes.source == 1 && extremes.captured_sheet == 0xc);
    empty();
}

static void source_levels_and_reserve()
{
    const auto epoch = fresh();
    graphics_input_publish_mouse(0, 0, 1, 0, 0, 0xa);
    graphics_input_publish_mouse(0, 0, 1, 0, 1, 0xa);
    graphics_input_publish_mouse(0, 0, 0, 0, 0, 0xa);
    key(22);
    graphics_input_publish_mouse(0, 0, 0, 0, 1, 0xa);
    const auto ps2_down = pop(), usb_down = pop(), ps2_up = pop(), held = pop(), usb_up = pop();
    assert(ps2_down.pointer_epoch == epoch + 1 && usb_down.pointer_epoch == epoch + 1);
    assert(ps2_up.pointer_epoch == epoch + 1 && held.pointer_epoch == epoch + 1);
    assert(usb_up.pointer_epoch == epoch + 2);
    assert(usb_down.source_buttons[0] == 1 && usb_down.source_buttons[1] == 1);
    assert(ps2_up.source_buttons[0] == 0 && ps2_up.source_buttons[1] == 1);
    empty();

    fresh();
    for (int index = 0; index < 960; ++index)
        graphics_input_publish_mouse(index, -index, 0, 0, 0, 0xa);
    for (int index = 0; index < 17; ++index)
        graphics_input_publish_mouse(1, 1, 0, 0, 0, 0xa);
    // All source edges remain critical, even without an aggregate transition.
    graphics_input_publish_mouse(0, 0, 1, 0, 0, 0xa);
    graphics_input_publish_mouse(0, 0, 1, 0, 1, 0xa);
    graphics_input_publish_mouse(0, 0, 0, 0, 0, 0xa);
    graphics_input_publish_mouse(0, 0, 1, -1, 1, 0xa);
    for (unsigned index = 0; index < 60; ++index) key(index);
    const auto overflow = graphics_input_take_overflow();
    assert(overflow.motion_dropped == 17 && overflow.critical_overflows == 0);
    for (int index = 0; index < 960; ++index)
    {
        const auto event = pop();
        assert(event.kind == GraphicsRawInputKind::Mouse && event.dx == index && event.dy == -index);
    }
    const auto first = pop(), second = pop(), third = pop(), wheel = pop();
    assert(first.source == 0 && first.buttons == 1 && second.source == 1 && second.buttons == 1);
    assert(third.source == 0 && third.buttons == 0 && third.source_buttons[1] == 1);
    assert(second.pointer_epoch == first.pointer_epoch && third.pointer_epoch == first.pointer_epoch);
    assert(wheel.kind == GraphicsRawInputKind::Mouse && wheel.wheel == -1);
    for (unsigned index = 0; index < 60; ++index)
    {
        const auto event = pop();
        assert(event.kind == GraphicsRawInputKind::Key && event.key.value == index);
    }
    empty();
    assert(graphics_input_take_overflow().motion_dropped == 0);
}

static void overflow_and_security_reset()
{
    auto epoch = fresh();
    for (unsigned index = 0; index < 1024; ++index) key(index);
    graphics_input_publish_mouse(12, 13, 1, 2, 0, 0xa);
    key(9999);
    const auto resync = pop(), following = pop();
    assert(resync.kind == GraphicsRawInputKind::Resync && resync.pointer_epoch > epoch);
    assert(resync.source_buttons[0] == 1 && resync.source_buttons[1] == 0 && resync.buttons == 1);
    assert(resync.dx == 0 && resync.dy == 0 && resync.wheel == 0 && resync.captured_sheet == 0);
    assert(following.kind == GraphicsRawInputKind::Key && following.key.value == 9999);
    assert(following.pointer_epoch == resync.pointer_epoch && following.sequence > resync.sequence);
    empty();
    auto overflow = graphics_input_take_overflow();
    assert(overflow.critical_overflows == 1 && overflow.motion_dropped == 0);

    fresh();
    graphics_input_publish_mouse(0, 0, 1, 0, 0, 0xa);
    graphics_input_publish_mouse(0, 0, 2, 0, 1, 0xb);
    pop(); pop();
    for (unsigned index = 0; index < 1024; ++index) key(index);
    key(123456); // The overflowing key is explicitly abandoned, not replayed.
    const auto key_overflow = pop();
    assert(key_overflow.kind == GraphicsRawInputKind::Resync && key_overflow.buttons == 3);
    assert(key_overflow.source_buttons[0] == 1 && key_overflow.source_buttons[1] == 2);
    empty();
    assert(graphics_input_take_overflow().critical_overflows == 1);

    key(333);
    graphics_input_publish_mouse(0, 0, 0, 0, 0, 0xa);
    graphics_input_reset();
    key(444);
    const auto security = pop(), new_key = pop();
    assert(security.kind == GraphicsRawInputKind::Resync && security.buttons == 2);
    assert(security.source_buttons[0] == 0 && security.source_buttons[1] == 2);
    assert(security.pointer_epoch > key_overflow.pointer_epoch && security.sequence > key_overflow.sequence);
    assert(new_key.kind == GraphicsRawInputKind::Key && new_key.key.value == 444);
    assert(new_key.pointer_epoch == security.pointer_epoch);
    empty();
    overflow = graphics_input_take_overflow();
    assert(overflow.critical_overflows == 0 && overflow.motion_dropped == 0);
}

static void wrap_and_irq_state()
{
    fresh();
    uint64_t previous = 0;
    for (unsigned round = 0; round < 600; ++round)
    {
        for (unsigned index = 0; index < 8; ++index) key(round * 8 + index);
        for (unsigned index = 0; index < 8; ++index)
        {
            const auto event = pop();
            assert(event.key.value == round * 8 + index && event.sequence > previous);
            previous = event.sequence;
        }
    }
    empty();
    test_irqs_enabled = false;
    key(123);
    GraphicsRawInput event {};
    assert(graphics_input_pop(&event) && !test_irqs_enabled);
    assert(!graphics_input_pop(&event) && !test_irqs_enabled);
    graphics_input_reset();
    graphics_input_take_overflow();
    assert(!test_irqs_enabled);
    test_irqs_enabled = true;
    assert(pop().kind == GraphicsRawInputKind::Resync);
    empty();
}

static void concurrent_publishers()
{
    const auto epoch = fresh();
    std::atomic<bool> start {false};
    std::thread producers[4];
    for (unsigned producer = 0; producer < 4; ++producer)
        producers[producer] = std::thread([&, producer]
        {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            for (unsigned index = 0; index < 128; ++index)
            {
                if (producer < 2)
                {
                    const ImeRawKey event {101 + producer, index, 0xa000 + producer, 0xe000 + producer};
                    graphics_input_publish_key(event);
                }
                else
                    graphics_input_publish_mouse(index, 400 + producer, 0, 0, producer - 2, 0xa000 + producer);
                assert(test_irqs_enabled);
            }
        });
    start.store(true, std::memory_order_release);
    for (auto &producer : producers) producer.join();
    bool seen[4][128] {};
    unsigned next[4] {};
    uint64_t previous = 0;
    for (unsigned count = 0; count < 512; ++count)
    {
        const auto event = pop();
        assert(event.sequence > previous && event.pointer_epoch == epoch);
        previous = event.sequence;
        unsigned producer, index;
        if (event.kind == GraphicsRawInputKind::Key)
        {
            producer = event.key.type - 101;
            index = event.key.value;
            assert(producer < 2 && event.key.modifiers == 0xe000 + producer);
            assert(event.key.sheet == 0xa000 + producer);
        }
        else
        {
            assert(event.kind == GraphicsRawInputKind::Mouse);
            producer = event.source + 2;
            index = event.dx;
            assert(producer < 4 && event.dy == 400 + static_cast<int>(producer));
        }
        assert(event.captured_sheet == 0xa000 + producer);
        assert(index < 128 && !seen[producer][index] && next[producer]++ == index);
        seen[producer][index] = true;
    }
    empty();
    for (unsigned producer = 0; producer < 4; ++producer) assert(next[producer] == 128);
    const auto overflow = graphics_input_take_overflow();
    assert(overflow.critical_overflows == 0 && overflow.motion_dropped == 0);
}

static uint64_t timestamp_clock()
{
    assert(test_irqs_enabled); // Clock sampling cannot extend the queue IRQ lock.
    return 123456789;
}

static void timestamps()
{
    fresh();
    graphics_input_set_clock(timestamp_clock);
    key(1); assert(pop().queued_ns == 123456789);
    graphics_input_publish_mouse(1, 2, 0, 0, 0, 0); assert(pop().queued_ns == 123456789);
    graphics_input_publish_absolute_mouse(5, 7, 0, 0, 0); assert(pop().queued_ns == 123456789);
    graphics_input_reset(); assert(pop().queued_ns == 123456789);
    graphics_input_set_clock(nullptr);
    key(2); assert(pop().queued_ns == 0);
    empty();
}

int main()
{
    timestamps();
    ordering_and_epochs();
    source_levels_and_reserve();
    overflow_and_security_reset();
    wrap_and_irq_state();
    for (unsigned pass = 0; pass < 8; ++pass) concurrent_publishers();
    std::puts("Production raw input queue: ordering/epochs, per-source edges, reserve, resync, wrap, IRQ state and concurrent exact-once PASS");
}
"""


class GraphicsInputQueueTests(unittest.TestCase):
    def test_ordering_capacity_security_and_concurrent_publication(self):
        with tempfile.TemporaryDirectory(prefix="xj380-graphics-input-") as directory:
            work = Path(directory)
            (work / "cpu").mkdir()
            (work / "cpu/lock.h").write_text(LOCK_ADAPTER)
            harness = work / "harness.cpp"
            harness.write_text(HARNESS)
            executable = work / "queue"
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
