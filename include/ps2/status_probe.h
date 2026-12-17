#pragma once

#include <stdint.h>

struct Ps2StatusSample
{
    uint64_t sequence{}, begin_ns{}, end_ns{}, epoch_before{}, epoch_after{}, irq12_reads{}, rx_seq{}, rx_ns{};
    uint32_t cpu{}, irq_cpu{}, busy_before{}, busy_after{};
    uint8_t status{};
};

// IRQ1/12 only bracket their existing data read. No new I/O, clock read, wait,
// allocation or logging occurs in these hooks. Overlapping readers invalidate
// the observer sample instead of pretending it describes one pending byte.
void ps2_status_read_begin();
void ps2_status_read_end(uint8_t irq, uint32_t cpu, uint64_t sequence = 0, uint64_t begin_ns = 0);

// Called by the sole input owner. Workers are boot-lived only for this bounded
// diagnostic session; the selected observer reads 0x64, never 0x60 or writes.
void ps2_status_service(uint64_t now, bool desktop_ready);

namespace ps2 {
// An observed interval is evidence only when both endpoints are cheap, stable,
// on a CPU distinct from the receiving CPU, and have the same read epoch.
class StatusIntervals
{
  public:
    static constexpr uint64_t CoverageNs = 10000000ULL;
    static constexpr uint64_t ReadNs = 250000ULL;
    struct Interval
    {
        uint64_t first{}, last{}, begin_ns{}, end_ns{}, epoch{}, irq12_reads{}, rx_seq{}, rx_ns{};
        uint32_t cpu{}, irq_cpu{}, samples{};
        uint8_t kind{}; // 0 unknown, 1 empty, 2 AUX ready, 3 keyboard ready.
    };
    uint64_t samples{}, valid{}, empty{}, aux{}, keyboard{}, unknown{}, errors{};
    uint64_t gap_max_ns{}, read_max_ns{}, covered_ns{}, unobserved_ns{}, invalid_clock{};
    uint64_t busy{}, raced{}, same_cpu{}, costly{};
    uint64_t first_ns{}, last_ns{}, prior_end_ns{}, read_total_ns{};
    Interval longest[3]{};

    void observe(const Ps2StatusSample &row)
    {
        ++samples;
        const bool clock_ok = row.end_ns >= row.begin_ns;
        const uint64_t cost = clock_ok ? row.end_ns - row.begin_ns : 0;
        if (samples == 1)
        {
            first_ns = row.begin_ns;
            prior_end_ns = last_.sequence ? last_.end_ns : row.begin_ns;
        }
        last_ns = row.end_ns;
        read_total_ns += cost;
        if (!clock_ok) ++invalid_clock;
        if (cost > read_max_ns) read_max_ns = cost;
        busy += bool(row.busy_before || row.busy_after);
        raced += row.epoch_before != row.epoch_after;
        same_cpu += row.cpu == row.irq_cpu || row.irq_cpu == uint32_t(-1);
        costly += clock_ok && cost > ReadNs;
        const bool stable = clock_ok && cost <= ReadNs && row.irq_cpu != uint32_t(-1) &&
                            row.cpu != row.irq_cpu && !row.busy_before && !row.busy_after &&
                            row.epoch_before == row.epoch_after && !(row.status & 0xc0);
        const uint8_t kind = !stable ? 0 : !(row.status & 1) ? 1 : row.status & 0x20 ? 2 : 3;
        valid += stable;
        unknown += !stable;
        errors += bool(row.status & 0xc0);
        empty += kind == 1;
        aux += kind == 2;
        keyboard += kind == 3;
        bool contiguous = false;
        if (last_.sequence)
        {
            if (row.begin_ns < last_.end_ns) ++invalid_clock;
            else
            {
                const auto gap = row.begin_ns - last_.end_ns;
                if (gap > gap_max_ns) gap_max_ns = gap;
                contiguous = row.sequence == last_.sequence + 1 && gap <= CoverageNs;
                // This is bounded sampling coverage, not proof about every
                // electrical transition between observations.
                if (contiguous && kind && previous_.kind) covered_ns += gap;
                else unobserved_ns += gap;
            }
        }
        const bool same = contiguous && kind && previous_.kind == kind &&
                          last_.epoch_after == row.epoch_before && last_.irq12_reads == row.irq12_reads &&
                          last_.cpu == row.cpu && last_.irq_cpu == row.irq_cpu;
        if (same)
        {
            previous_.last = row.sequence;
            previous_.end_ns = row.end_ns;
            ++previous_.samples;
        }
        else
            previous_ = {row.sequence, row.sequence, row.begin_ns, row.end_ns, row.epoch_after,
                         row.irq12_reads, row.rx_seq, row.rx_ns, row.cpu, row.irq_cpu, 1, kind};
        if (kind)
        {
            auto &longest = this->longest[kind - 1];
            if (!longest.kind || previous_.end_ns - previous_.begin_ns > longest.end_ns - longest.begin_ns)
                longest = previous_;
        }
        last_ = row;
    }

    void next_report()
    {
        // Preserve only the endpoint, so a long interval cannot be duplicated
        // across reports. The next sample may extend that single endpoint.
        samples = valid = empty = aux = keyboard = unknown = errors = 0;
        gap_max_ns = read_max_ns = covered_ns = unobserved_ns = invalid_clock = 0;
        busy = raced = same_cpu = costly = 0;
        first_ns = last_ns = prior_end_ns = read_total_ns = 0;
        for (auto &value : longest) value = {};
        if (last_.sequence)
            previous_ = {last_.sequence, last_.sequence, last_.begin_ns, last_.end_ns, last_.epoch_after,
                         last_.irq12_reads, last_.rx_seq, last_.rx_ns, last_.cpu, last_.irq_cpu, 1, previous_.kind};
    }

  private:
    Ps2StatusSample last_{};
    Interval previous_{};
};
} // namespace ps2
