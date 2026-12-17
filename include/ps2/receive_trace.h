#pragma once

#include <stdint.h>

// Product-module diagnostics only: no provider ABI or PS/2 protocol change.
struct Ps2ReceiveSample
{
    uint64_t sequence{}, begin_ns{}, end_ns{}, begin_tsc{}, end_tsc{}, input_sequence{};
    uint64_t policy_epoch{};
    uint32_t cpu{};
    uint8_t irq{}, status{}, byte{}, phase_before{}, phase_after{}, policy{};
    bool complete{}, vmware{};
};

// Bounded try-lock ring. A producer never waits for an interrupted reader or
// another CPU, and loss is explicit. Callers sample clocks outside the ring.
class Ps2ReceiveRing
{
  public:
    static constexpr uint32_t Capacity = 4096;
    uint64_t next_sequence() { return __atomic_add_fetch(&sequence_, 1ULL, __ATOMIC_RELAXED); }
    bool push(const Ps2ReceiveSample &value)
    {
        unsigned expected = 0;
        if (!__atomic_compare_exchange_n(&busy_, &expected, 1U, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        {
            __atomic_add_fetch(&lost_, 1ULL, __ATOMIC_RELAXED);
            return false;
        }
        bool accepted = count_ != Capacity;
        if (accepted)
        {
            samples_[(tail_ + count_) % Capacity] = value;
            ++count_;
        }
        else __atomic_add_fetch(&lost_, 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&busy_, 0U, __ATOMIC_RELEASE);
        return accepted;
    }
    bool pop(Ps2ReceiveSample &value)
    {
        unsigned expected = 0;
        if (!__atomic_compare_exchange_n(&busy_, &expected, 1U, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return false;
        const bool ready = count_ != 0;
        if (ready)
        {
            value = samples_[tail_];
            tail_ = (tail_ + 1) % Capacity;
            --count_;
        }
        __atomic_store_n(&busy_, 0U, __ATOMIC_RELEASE);
        return ready;
    }
    uint64_t take_lost() { return __atomic_exchange_n(&lost_, 0ULL, __ATOMIC_RELAXED); }
    uint64_t produced() const { return __atomic_load_n(&sequence_, __ATOMIC_RELAXED); }

  private:
    unsigned busy_{}, tail_{}, count_{};
    uint64_t sequence_{}, lost_{};
    Ps2ReceiveSample samples_[Capacity]{};
};

Ps2ReceiveSample ps2_receive_begin(uint8_t irq, uint8_t status, uint8_t byte, uint8_t phase, bool vmware);
void ps2_receive_end(Ps2ReceiveSample sample, uint8_t phase, bool complete, uint64_t input_sequence);
// The existing single input owner drains and formats outside IRQ context.
void ps2_receive_report(uint64_t now);
