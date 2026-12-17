#pragma once

#include <stdint.h>

namespace gpu {
// Fixed, independently sampled counters. The input task updates these; only
// the display task drains/logs them, preserving the file logger's one producer.
class InputTiming
{
  public:
    enum Stage { Queue, WindowGate, CursorService, Count };
    struct Sample { uint64_t count, total, maximum; };
    void record(Stage stage, uint64_t first, uint64_t last)
    {
        if (!first || last < first) return;
        auto &s = values_[stage];
        const uint64_t elapsed = last - first;
        __atomic_add_fetch(&s.count, 1ULL, __ATOMIC_RELAXED);
        __atomic_add_fetch(&s.total, elapsed, __ATOMIC_RELAXED);
        uint64_t old = __atomic_load_n(&s.maximum, __ATOMIC_RELAXED);
        while (elapsed > old && !__atomic_compare_exchange_n(&s.maximum, &old, elapsed, false,
                                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }
    Sample take(Stage stage)
    {
        auto &s = values_[stage];
        return {__atomic_exchange_n(&s.count, 0ULL, __ATOMIC_RELAXED),
                __atomic_exchange_n(&s.total, 0ULL, __ATOMIC_RELAXED),
                __atomic_exchange_n(&s.maximum, 0ULL, __ATOMIC_RELAXED)};
    }
  private:
    Sample values_[Count]{};
};
} // namespace gpu
