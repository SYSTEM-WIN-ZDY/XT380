#pragma once

#include <graphics/cursor_observation.h>
#include <graphics/raw_input.h>

namespace gpu {
// The sole input consumer produces records and drains them after cursor service.
// Never call pop() from the compositor after input-worker separation.
// No producer logging, allocation, waiting, locks, or clock reads. A full ring
// drops diagnostics only, never input. The release/acquire indices publish a
// complete record, unlike independently exchanged count/total/max counters.
class InputTrace
{
  public:
    struct Sample
    {
        uint64_t sequence, batch_last_sequence;
        uint64_t irq_sequence, irq_ns;
        uint8_t policy;
        uint64_t policy_epoch;
        uint64_t capture_ns, publish_start_ns, dequeue_ns, applied_ns;
        uint64_t service_begin_ns, service_end_ns;
        GraphicsCursorObservation native;
        uint8_t kind, source;
        bool canceled;
    };
    // Hold several seconds of 1 kHz pointer reports if the compositor worker
    // is temporarily delayed. Lost diagnostic samples remain explicitly counted.
    static constexpr uint32_t Capacity = 2048, BatchCapacity = 64;

    void dequeued(const GraphicsRawInput &event, uint64_t now)
    {
        const bool pointer = event.kind == GraphicsRawInputKind::Mouse ||
                             event.kind == GraphicsRawInputKind::AbsoluteMouse;
        if (!pointer && event.kind != GraphicsRawInputKind::Key)
        {
            // A security/device barrier invalidates the pending pointer batch
            // as a claim about which position the following update represents.
            for (uint32_t i = 0; i < pending_count_; ++i) pending_[i].canceled = true;
            return;
        }
        Sample sample{};
        sample.sequence = event.sequence;
        sample.capture_ns = event.timestamp_ns;
        sample.irq_sequence = event.ps2_irq_sequence;
        sample.irq_ns = event.ps2_irq_ns;
        sample.policy = event.cadence_policy;
        sample.policy_epoch = event.cadence_epoch;
        // This existing timestamp is BEFORE the IRQ-saving publication lock;
        // do not label it as an exact completed-enqueue timestamp.
        sample.publish_start_ns = event.queued_ns;
        sample.dequeue_ns = now;
        sample.kind = pointer ? 1 : 0;
        sample.source = pointer ? event.source : 0;
        if (!pointer) { key_ = sample; return; }
        batch_last_sequence_ = event.sequence;
        if (pending_count_ == BatchCapacity)
        {
            __atomic_add_fetch(&dropped_, 1ULL, __ATOMIC_RELAXED);
            return;
        }
        pending_[pending_count_++] = sample;
    }

    void applied(uint64_t sequence, uint64_t now)
    {
        if (key_.sequence == sequence)
        {
            key_.applied_ns = now;
            push(key_);
            key_ = {};
        }
        else
            for (uint32_t i = pending_count_; i; --i)
                if (pending_[i - 1].sequence == sequence)
                {
                    pending_[i - 1].applied_ns = now;
                    break;
                }
    }

    void cursor_serviced(uint64_t begin, uint64_t end, const GraphicsCursorObservation &native)
    {
        for (uint32_t i = 0; i < pending_count_; ++i)
        {
            auto &sample = pending_[i];
            sample.batch_last_sequence = batch_last_sequence_;
            sample.service_begin_ns = begin;
            sample.service_end_ns = end;
            sample.native = native;
            push(sample);
        }
        pending_count_ = 0;
        batch_last_sequence_ = 0;
    }

    bool pop(Sample *sample)
    {
        if (!sample) return false;
        const uint64_t tail = __atomic_load_n(&tail_, __ATOMIC_RELAXED);
        if (tail == __atomic_load_n(&head_, __ATOMIC_ACQUIRE)) return false;
        *sample = samples_[tail % Capacity];
        __atomic_store_n(&tail_, tail + 1, __ATOMIC_RELEASE);
        return true;
    }

    uint64_t take_dropped() { return __atomic_exchange_n(&dropped_, 0ULL, __ATOMIC_RELAXED); }

  private:
    void push(const Sample &sample)
    {
        const uint64_t head = __atomic_load_n(&head_, __ATOMIC_RELAXED);
        if (head - __atomic_load_n(&tail_, __ATOMIC_ACQUIRE) == Capacity)
        {
            __atomic_add_fetch(&dropped_, 1ULL, __ATOMIC_RELAXED);
            return;
        }
        samples_[head % Capacity] = sample;
        __atomic_store_n(&head_, head + 1, __ATOMIC_RELEASE);
    }

    alignas(64) uint64_t head_{};
    alignas(64) uint64_t tail_{};
    uint64_t dropped_{};
    Sample samples_[Capacity]{}, pending_[BatchCapacity]{}, key_{};
    uint64_t batch_last_sequence_{};
    uint32_t pending_count_{};
};
} // namespace gpu
