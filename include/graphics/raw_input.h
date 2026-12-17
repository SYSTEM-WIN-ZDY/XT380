#pragma once

#include <stdint.h>

// Product-private input records. The provider kernel does not consume this ABI.
struct ImeRawKey
{
    uint64_t type, value, sheet;
    uint32_t modifiers;
    uint32_t evdev_key{}; // Physical key; zero for synthesized legacy events.
};

enum class GraphicsRawInputKind : uint8_t
{
    Key,
    Mouse,
    Resync,
    AbsoluteMouse,
    MouseResync,
};

struct GraphicsRawInput
{
    GraphicsRawInputKind kind;
    ImeRawKey key;
    int dx, dy, wheel;
    int absolute_x, absolute_y;
    uint8_t buttons, source; // Mouse source: 0 = PS/2, 1 = USB.
    uint64_t pointer_epoch;
    uint64_t captured_sheet;
    uint64_t sequence;
    uint64_t queued_ns; // Optional module clock, sampled before the IRQ-saving queue lock.
    uint64_t ps2_irq_sequence{}, ps2_irq_ns{};
    uint8_t cadence_policy{};
    uint64_t cadence_epoch{};
    uint64_t timestamp_ns; // Complete report capture time, before queueing/GUI work.
    // Resync restores these levels without synthesizing button edges.
    uint8_t source_buttons[2];
    uint64_t device_epoch{};
};

struct GraphicsPointerSource
{
    uint64_t epoch, sequence;
    bool relative;
    uint8_t source;
};

struct GraphicsInputOverflow
{
    uint64_t motion_dropped;
    uint64_t critical_overflows;
};

// Both producers publish under one IRQ-saving lock. Pure motion may be dropped
// under pressure to reserve space for keys, button transitions, and wheel input.
void graphics_input_publish_key(const ImeRawKey &key);
void graphics_input_publish_mouse(int dx, int dy, uint8_t buttons, int wheel,
                                  uint8_t source, uint64_t captured_sheet);
void graphics_input_publish_absolute_mouse(int x, int y, uint8_t buttons, int wheel,
                                           uint64_t captured_sheet);
// Native PS/2 reports carry an IRQ identity through the private module queue.
uint64_t graphics_input_publish_ps2_mouse(int dx, int dy, uint8_t buttons, int wheel, uint64_t captured_sheet,
                                          uint64_t irq_sequence, uint64_t irq_ns, uint64_t irq_identity);
bool graphics_input_pop(GraphicsRawInput *event);

// Security transitions discard queued input and publish the latest button
// levels as Resync. Callers must invalidate any focus-retarget mapping on it.
void graphics_input_reset();
void graphics_input_resync_mouse_source(uint8_t source);
GraphicsPointerSource graphics_input_pointer_source();
GraphicsInputOverflow graphics_input_take_overflow();

// Install once at module startup. The callback must be IRQ-safe and nonblocking.
// Null keeps timestamp collection disabled (including hosted queue tests).
using GraphicsInputClock = uint64_t (*)();
void graphics_input_set_clock(GraphicsInputClock clock);
