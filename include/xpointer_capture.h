// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#ifndef __cplusplus
#    include <stdbool.h>
#endif

// Explicit window-control opt-in. QUERY with handle zero is also permitted.
// These capabilities describe the current report source, not a synthesized
// difference between absolute desktop positions.
#define XPOINTER_CAP_INTERFACE 1U
#define XPOINTER_CAP_RELATIVE 2U
#define XPOINTER_CAP_CAPTURE 4U

// A separate envelope in the existing 32-byte message. Bit 63 remains reserved
// for the legacy timed-pointer format. Tokens never wrap or get reused by another lease.
#define XPOINTER_CAPTURE_FLAG (1ULL << 62)
#define XPOINTER_CAPTURE_TOKEN_MASK 0xffffffffULL

enum XPointerCaptureMessage
{
    XPOINTER_CAPTURE_MOTION = 29,
    XPOINTER_CAPTURE_CANCEL = 30,
    XPOINTER_CAPTURE_BUTTON = 31,
    XPOINTER_CAPTURE_AXIS = 32
};

enum XPointerCaptureCancel
{
    XPOINTER_CANCEL_FOCUS = 1,
    XPOINTER_CANCEL_WINDOW = 2,
    XPOINTER_CANCEL_SECURITY = 3,
    XPOINTER_CANCEL_DEVICE = 4,
    XPOINTER_CANCEL_DELIVERY = 5,
    XPOINTER_CANCEL_RANGE = 6
};

static inline uint64_t xpointer_capture_type(uint32_t kind, uint32_t token)
{
    return XPOINTER_CAPTURE_FLAG | ((uint64_t)token << 8) | kind;
}

static inline uint64_t xpointer_capture_pair(int32_t x, int32_t y)
{
    return (uint64_t)(uint32_t)x | ((uint64_t)(uint32_t)y << 32);
}

struct XPointerCaptureEvent
{
    uint32_t kind, token;
    uint64_t timestamp_ns;
    int32_t x, y;
};

// MOTION: positive x = right, positive y = down, in unscaled device counts.
// Captured logical motion deliberately uses the same counts (no acceleration
// or desktop speed scaling). The adapter converts both to Wayland 24.8 units.
// BUTTON: x = evdev button, y = pressed. AXIS: x = configured wheel steps.
// CANCEL: x = reason. Every event carries the capture token and monotonic time.
static inline bool xpointer_decode_capture(uint64_t type, uint64_t high, uint64_t low,
                                           struct XPointerCaptureEvent *event)
{
    const uint64_t allowed = XPOINTER_CAPTURE_FLAG | (XPOINTER_CAPTURE_TOKEN_MASK << 8) | 0xffU;
    if (!event || !(type & XPOINTER_CAPTURE_FLAG) || (type & ~allowed)) return false;
    const uint32_t kind = (uint32_t)(type & 0xffU), token = (uint32_t)(type >> 8);
    if (!token || kind < XPOINTER_CAPTURE_MOTION || kind > XPOINTER_CAPTURE_AXIS) return false;
    event->kind = kind;
    event->token = token;
    event->timestamp_ns = high;
    event->x = (int32_t)(uint32_t)low;
    event->y = (int32_t)(uint32_t)(low >> 32);
    return true;
}
