#pragma once

#include <stdint.h>
#ifndef __cplusplus
#    include <stdbool.h>
#endif

// Opt-in wire format within the existing 32-byte window message. Legacy
// callbacks keep their original type/coordinate arguments and record size.
#define XAPI_MSG_TIMED_POINTER 1ULL
#define XPOINTER_MESSAGE_FLAG  (1ULL << 63)
#define XPOINTER_SEQUENCE_MASK ((1ULL << 55) - 1)
#define MSG_POINTER_CANCEL     28

static inline uint64_t xpointer_message_type(uint64_t type, uint64_t sequence)
{
    return XPOINTER_MESSAGE_FLAG | ((sequence & XPOINTER_SEQUENCE_MASK) << 8) | (type & 0xffU);
}

static inline uint64_t xpointer_message_position(int32_t x, int32_t y)
{
    return (uint64_t)(uint32_t)x | ((uint64_t)(uint32_t)y << 32);
}

// Decode before filtering message types or queuing application events. The
// sequence is diagnostic ordering metadata; unrelated input may leave gaps.
// timestamp_ns is capture time on the kernel's monotonic clock, including zero.
static inline bool xapi_DecodePointerMessage(uint64_t *type, uint64_t *high, uint64_t *low, uint64_t *timestamp_ns,
                                             uint64_t *sequence)
{
    if (!(*type & XPOINTER_MESSAGE_FLAG)) return false;
    if (sequence) *sequence = (*type >> 8) & XPOINTER_SEQUENCE_MASK;
    *type             &= 0xffU;
    *timestamp_ns      = *high;
    uint64_t position  = *low;
    *high              = (uint64_t)(int64_t)(int32_t)(uint32_t)position;
    *low               = (uint64_t)(int64_t)(int32_t)(uint32_t)(position >> 32);
    return true;
}
