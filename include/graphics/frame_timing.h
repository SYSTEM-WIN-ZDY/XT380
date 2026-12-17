#pragma once

#include <stdint.h>

#include "../../kmod/gpu/include/graphics/frame_timing.h"

namespace gpu {
// Metadata only. The damage queue serializes requests; the graphics worker
// owns frames after dequeue. Times are host-observed wall time, not GPU ticks.
struct FrameRequestTime
{
    uint64_t first_ns{}, last_ns{}, full_ns{}, requests{}, full_requests{};

    void add(uint64_t now, bool full)
    {
        // Producers read their clocks before the damage lock. Lock arrival
        // order may differ from request order on different CPUs.
        if (!requests || now < first_ns) first_ns = now;
        if (!requests || now > last_ns) last_ns = now;
        ++requests;
        if (full)
        {
            if (!full_requests || now < full_ns) full_ns = now;
            ++full_requests;
        }
    }
};

struct FrameTime
{
    FrameRequestTime request{};
    uint64_t id{}, started_ns{}, ready_ns{}, submitted_ns{}, completed_ns{}, generation{}, coalesced{};
    uint32_t width{}, height{};
    bool full{}, failed{}, gpu_completion{}, direct_present{};
    int32_t status{};
};

// No allocation, clocks, I/O, pointers or locks. A pending presentation and a
// newer unpublished frame are distinct: completing the former must never
// consume the latter. ready() may coalesce frames skipped before submission.
class FrameTimingTracker {
  public:
    void begin(uint64_t now)
    {
        composing_ = true;
        activity_ns_ = now;
    }

    void ready(FrameTime frame, uint64_t generation)
    {
        if (!frame.request.requests) return;
        composing_ = false;
        activity_ns_ = frame.ready_ns;
        frame.id = ++next_id_;
        frame.generation = generation;
        if (staged_.request.requests)
        {
            if (staged_.request.first_ns < frame.request.first_ns) frame.request.first_ns = staged_.request.first_ns;
            if (staged_.request.last_ns > frame.request.last_ns) frame.request.last_ns = staged_.request.last_ns;
            if (staged_.request.full_requests &&
                (!frame.request.full_requests || staged_.request.full_ns < frame.request.full_ns))
                frame.request.full_ns = staged_.request.full_ns;
            frame.request.requests += staged_.request.requests;
            frame.request.full_requests += staged_.request.full_requests;
            frame.coalesced += staged_.coalesced + 1;
            frame.full = frame.full || staged_.full;
            frame.failed = frame.failed || staged_.failed;
            // Measure this newest capture separately from time spent waiting
            // for an older frame which was never submitted for display.
        }
        staged_ = frame;
    }

    bool submit(uint64_t now, uint64_t generation)
    {
        if (pending_.request.requests || !staged_.request.requests || staged_.generation > generation) return false;
        pending_ = staged_;
        pending_.submitted_ns = now;
        staged_ = {};
        return true;
    }

    bool complete(uint64_t now, bool success, FrameTime &result)
    {
        if (!pending_.request.requests) return false;
        pending_.completed_ns = now;
        pending_.failed = pending_.failed || !success;
        result = pending_;
        pending_ = {};
        // A long present is still display activity. Deferred diagnostics must
        // wait for a quiet interval after completion, not after frame capture.
        activity_ns_ = now;
        return true;
    }

    static uint64_t elapsed(uint64_t first, uint64_t last)
    {
        return last >= first ? last - first : 0;
    }

    void record(const FrameTime &frame)
    {
        if (count_ == kRecords)
        {
            tail_ = (tail_ + 1) % kRecords;
            --count_;
            ++dropped_;
        }
        records_[(tail_ + count_) % kRecords] = frame;
        ++count_;
    }

    bool pop(FrameTime &frame)
    {
        if (!count_) return false;
        frame = records_[tail_];
        tail_ = (tail_ + 1) % kRecords;
        --count_;
        return true;
    }

    uint64_t take_dropped()
    {
        uint64_t result = dropped_;
        dropped_ = 0;
        return result;
    }

    bool idle(uint64_t now, uint64_t duration) const
    {
        return !composing_ && !staged_.request.requests && !pending_.request.requests && now >= activity_ns_ &&
               now - activity_ns_ >= duration;
    }

  private:
    static constexpr uint32_t kRecords = 256;
    uint64_t next_id_{};
    FrameTime staged_{}, pending_{};
    FrameTime records_[kRecords]{};
    uint64_t activity_ns_{}, dropped_{};
    uint32_t tail_{}, count_{};
    bool composing_{};
};
} // namespace gpu
