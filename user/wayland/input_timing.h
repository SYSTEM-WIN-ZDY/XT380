// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

// Optional diagnostic memory only. The ordinary service has no timing ring,
// counters or TSC reads. Never log, allocate, wait or enter a syscall here:
// native callbacks only capture a timestamp alongside their existing queue.
namespace wayland_timing
{
enum Phase : uint32_t
{
    Clock = 1, NativeDispatch, DispatchDone, Enqueue, Send, ReceiveBegin,
    ReceiveDone, PresentBegin, PresentDone,
};

#ifdef XJ380_WAYLAND_INPUT_TIMING
struct Record
{
    uint64_t sequence, ticks, first, last;
    uint32_t phase, client, a, b;
    uint64_t detail, published_sequence;
};
static_assert(sizeof(Record) == 64, "diagnostic reader layout");
static constexpr unsigned capacity = 4096;
static Record records[capacity];
static uint64_t published;

inline uint64_t ticks()
{
    uint32_t low, high;
    asm volatile("lfence; rdtsc" : "=a"(low), "=d"(high) :: "memory");
    return (uint64_t(high) << 32) | low;
}

// The service loop is the sole ring writer. A reader must require matching
// nonzero sequence fields and reject records overwritten during its read.
inline void note(Phase phase, uint32_t client, uint32_t a, uint32_t b,
                 uint64_t first = 0, uint64_t last = 0, uint64_t detail = 0)
{
    uint64_t next = published + 1;
    Record &record = records[(next - 1) % capacity];
    __atomic_store_n(&record.sequence, 0, __ATOMIC_RELEASE);
    record.ticks = ticks();
    record.first = first;
    record.last = last;
    record.phase = phase;
    record.client = client;
    record.a = a;
    record.b = b;
    record.detail = detail;
    record.published_sequence = next;
    __atomic_store_n(&record.sequence, next, __ATOMIC_RELEASE);
    __atomic_store_n(&published, next, __ATOMIC_RELEASE);
}

struct PresentScope
{
    uint32_t client, surface;
    PresentScope(uint32_t id, uint32_t object, uint32_t width, uint32_t height)
        : client(id), surface(object)
    {
        note(PresentBegin, client, surface, 0, width, height);
    }
    ~PresentScope() { note(PresentDone, client, surface, 0); }
};
#endif
} // namespace wayland_timing
