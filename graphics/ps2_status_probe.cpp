#include <ps2/status_probe.h>
#include <graphics/diagnostic_log.h>
#include <proto.hpp>
#include <task/kernel_worker.h>
#include <task/scheduler.h>

namespace {
uint64_t read_epoch, irq12_reads, rx_sequence, rx_begin_ns;
uint32_t readers, irq_cpu = uint32_t(-1);
constexpr unsigned Capacity = 4096, Workers = 4;
constexpr uint64_t DurationNs = 90000000000ULL;
struct Slot { uint32_t cpu, started; };
Slot slots[Workers];
// Zero is pending, 1..Workers is selected, Unavailable is terminal. One CAS
// arbitrates selection and timeout, so late starters cannot revive a closed probe.
constexpr uint32_t Unavailable = uint32_t(-1);
uint32_t selected, done;
unsigned launched;
uint64_t started_ns, report_ns, report_sequence, produced, lost;
uint64_t observation_begin_ns, observation_end_ns, last_sample_ns;
uint32_t head, tail;
Ps2StatusSample ring[Capacity];
ps2::StatusIntervals intervals;
bool final_report;

uint32_t local_cpu()
{
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1U), "c"(0U));
    return ebx >> 24;
}

bool push(Ps2StatusSample row)
{
    row.sequence = __atomic_add_fetch(&produced, 1ULL, __ATOMIC_RELAXED);
    const auto write = __atomic_load_n(&head, __ATOMIC_RELAXED);
    const auto read = __atomic_load_n(&tail, __ATOMIC_ACQUIRE);
    if (uint32_t(write - read) == Capacity)
    {
        __atomic_add_fetch(&lost, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    ring[write % Capacity] = row;
    __atomic_store_n(&head, write + 1U, __ATOMIC_RELEASE);
    return true;
}

bool pop(Ps2StatusSample &row)
{
    const auto read = __atomic_load_n(&tail, __ATOMIC_RELAXED);
    if (read == __atomic_load_n(&head, __ATOMIC_ACQUIRE)) return false;
    row = ring[read % Capacity];
    __atomic_store_n(&tail, read + 1U, __ATOMIC_RELEASE);
    return true;
}

void try_select_worker(unsigned index, uint32_t cpu)
{
    const auto target = __atomic_load_n(&irq_cpu, __ATOMIC_ACQUIRE);
    uint32_t expected = 0;
    if (target != uint32_t(-1) && target != cpu)
        __atomic_compare_exchange_n(&selected, &expected, index + 1U, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

bool close_selection()
{
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(&selected, &expected, Unavailable, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

void observer(void *argument)
{
    const unsigned index = static_cast<Slot *>(argument) - slots;
    const auto cpu = local_cpu();
    __atomic_store_n(&slots[index].cpu, cpu, __ATOMIC_RELAXED);
    try_select_worker(index, cpu);
    // Publish started only after the first eligibility check. In particular,
    // the last worker gets a chance to select before service exhausts placement.
    __atomic_store_n(&slots[index].started, 1U, __ATOMIC_RELEASE);
    // Existing workers do not migrate. Never edit published TCBs or CPU queues.
    // Same-CPU candidates wait briefly while bounded placement tries another CPU.
    for (unsigned attempts = 0; attempts < 2500; ++attempts)
    {
        const auto chosen = __atomic_load_n(&selected, __ATOMIC_ACQUIRE);
        if (chosen)
        {
            if (chosen != index + 1U) return;
            break;
        }
        scheduler_sleep_ns(4000000ULL);
        try_select_worker(index, cpu);
    }
    if (__atomic_load_n(&selected, __ATOMIC_ACQUIRE) != index + 1U) return;

    const auto begin = nanoTime();
    observation_begin_ns = begin;
    for (unsigned count = 0; count < 90000; ++count)
    {
        Ps2StatusSample row{};
        row.begin_ns = nanoTime();
        if (row.begin_ns < begin || row.begin_ns - begin >= DurationNs) break;
        row.cpu = cpu;
        row.epoch_before = __atomic_load_n(&read_epoch, __ATOMIC_ACQUIRE);
        row.busy_before = __atomic_load_n(&readers, __ATOMIC_ACQUIRE);
        row.irq12_reads = __atomic_load_n(&irq12_reads, __ATOMIC_ACQUIRE);
        row.irq_cpu = __atomic_load_n(&irq_cpu, __ATOMIC_ACQUIRE);
        row.rx_seq = __atomic_load_n(&rx_sequence, __ATOMIC_ACQUIRE);
        row.rx_ns = __atomic_load_n(&rx_begin_ns, __ATOMIC_ACQUIRE);
        row.status = inb(0x64);
        row.busy_after = __atomic_load_n(&readers, __ATOMIC_ACQUIRE);
        row.epoch_after = __atomic_load_n(&read_epoch, __ATOMIC_ACQUIRE);
        row.end_ns = nanoTime();
        last_sample_ns = row.end_ns;
        push(row);
        scheduler_sleep_ns(1000000ULL);
    }
    observation_end_ns = nanoTime();
    __atomic_store_n(&done, 1U, __ATOMIC_RELEASE);
}

void report(uint64_t now)
{
    Ps2StatusSample row{};
    uint64_t first = 0, last = 0;
    for (unsigned i = 0; i < Capacity && pop(row); ++i)
    {
        if (!first) first = row.sequence;
        last = row.sequence;
        intervals.observe(row);
    }
    now = nanoTime(); // Samples may have arrived after the service caller read its clock.
    const auto dropped = __atomic_exchange_n(&lost, 0ULL, __ATOMIC_RELAXED);
    if (first || dropped)
    {
        const auto id = ++report_sequence;
        unsigned details = 0;
        for (const auto &span : intervals.longest) details += span.kind != 0;
        const auto chosen = __atomic_load_n(&selected, __ATOMIC_ACQUIRE);
        graphics_diagnostics_printf(
            "PS2_PORT schema=1 report=%llu ns=%llu first=%llu last=%llu produced=%llu samples=%llu "
            "valid=%llu empty=%llu aux=%llu keys=%llu unknown=%llu errors=%llu gap_max_ns=%llu "
            "read_max_ns=%llu covered_ns=%llu unobserved_ns=%llu invalid_clock=%llu lost=%llu "
            "details=%u cpu=%u irq_cpu=%u coverage_limit_ns=%llu read_limit_ns=%llu "
            "busy=%llu raced=%llu same_cpu=%llu costly=%llu "
            "first_ns=%llu last_ns=%llu prior_end_ns=%llu read_total_ns=%llu\n",
            id, now, first, last, __atomic_load_n(&produced, __ATOMIC_ACQUIRE), intervals.samples,
            intervals.valid, intervals.empty, intervals.aux, intervals.keyboard, intervals.unknown,
            intervals.errors, intervals.gap_max_ns, intervals.read_max_ns, intervals.covered_ns,
            intervals.unobserved_ns, intervals.invalid_clock, dropped, details,
            chosen && chosen != Unavailable ? __atomic_load_n(&slots[chosen - 1].cpu, __ATOMIC_ACQUIRE) : uint32_t(-1),
            __atomic_load_n(&irq_cpu, __ATOMIC_ACQUIRE), ps2::StatusIntervals::CoverageNs,
            ps2::StatusIntervals::ReadNs, intervals.busy, intervals.raced, intervals.same_cpu, intervals.costly,
            intervals.first_ns, intervals.last_ns, intervals.prior_end_ns, intervals.read_total_ns);
        for (const auto &span : intervals.longest)
            if (span.kind)
                graphics_diagnostics_printf(
                    "PS2_PORT_SPAN report=%llu kind=%u first=%llu last=%llu begin_ns=%llu end_ns=%llu "
                    "epoch=%llu irq12_reads=%llu rx_seq=%llu rx_ns=%llu cpu=%u irq_cpu=%u samples=%u\n",
                    id, span.kind, span.first, span.last, span.begin_ns, span.end_ns, span.epoch,
                    span.irq12_reads, span.rx_seq, span.rx_ns, span.cpu, span.irq_cpu, span.samples);
        graphics_diagnostics_printf("PS2_PORT_END report=%llu details=%u lost=%llu\n", id, details, dropped);
        intervals.next_report();
    }
    if (__atomic_load_n(&done, __ATOMIC_ACQUIRE) && !final_report &&
        __atomic_load_n(&head, __ATOMIC_ACQUIRE) == __atomic_load_n(&tail, __ATOMIC_RELAXED))
    {
        final_report = true;
        // Completion may have raced the drain/clock above. Read after the
        // acquire of done so its timestamp cannot precede the worker's end.
        now = nanoTime();
        graphics_diagnostics_printf(
            "PS2_PORT_DONE schema=1 ns=%llu produced=%llu reports=%llu observer_begin_ns=%llu "
            "observer_end_ns=%llu last_sample_ns=%llu\n", now,
            __atomic_load_n(&produced, __ATOMIC_ACQUIRE), report_sequence,
            observation_begin_ns, observation_end_ns, last_sample_ns);
        write_serial_fmt("ps2 status: observer done samples=%llu reports=%llu\n",
                         __atomic_load_n(&produced, __ATOMIC_ACQUIRE), report_sequence);
    }
}
} // namespace

void ps2_status_read_begin()
{
    __atomic_add_fetch(&readers, 1U, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&read_epoch, 1ULL, __ATOMIC_RELEASE);
}

void ps2_status_read_end(uint8_t irq, uint32_t cpu, uint64_t sequence, uint64_t begin_ns)
{
    if (irq == 12)
    {
        __atomic_store_n(&irq_cpu, cpu, __ATOMIC_RELEASE);
        __atomic_store_n(&rx_sequence, sequence, __ATOMIC_RELEASE);
        __atomic_store_n(&rx_begin_ns, begin_ns, __ATOMIC_RELEASE);
        __atomic_add_fetch(&irq12_reads, 1ULL, __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(&read_epoch, 1ULL, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&readers, 1U, __ATOMIC_RELEASE);
}

void ps2_status_service(uint64_t now, bool desktop_ready)
{
    if (!desktop_ready || __atomic_load_n(&irq_cpu, __ATOMIC_ACQUIRE) == uint32_t(-1)) return;
    if (!started_ns)
    {
        started_ns = now ? now : 1;
        graphics_diagnostics_printf("PS2_PORT_BEGIN schema=1 ns=%llu duration_ns=%llu workers_max=%u\n",
                                    now, DurationNs, Workers);
    }
    if (!__atomic_load_n(&selected, __ATOMIC_ACQUIRE))
    {
        if (launched && __atomic_load_n(&slots[launched - 1].started, __ATOMIC_ACQUIRE))
            graphics_diagnostics_printf("PS2_PORT_WORKER slot=%u cpu=%u irq_cpu=%u\n", launched,
                __atomic_load_n(&slots[launched - 1].cpu, __ATOMIC_ACQUIRE),
                __atomic_load_n(&irq_cpu, __ATOMIC_ACQUIRE));
        if ((launched == Workers && __atomic_load_n(&slots[launched - 1].started, __ATOMIC_ACQUIRE)) ||
            now < started_ns || now - started_ns >= 10000000000ULL)
        {
            if (close_selection())
                graphics_diagnostics_printf("PS2_PORT_UNAVAILABLE schema=1 ns=%llu reason=no-independent-worker\n", now);
        }
        else if (!launched || __atomic_load_n(&slots[launched - 1].started, __ATOMIC_ACQUIRE))
        {
            auto *slot = &slots[launched++];
            const auto tid = int64_t(create_kernel_worker(reinterpret_cast<void *>(observer), slot, "ps2-status"));
            if (tid < 0)
            {
                if (close_selection())
                    graphics_diagnostics_printf("PS2_PORT_UNAVAILABLE schema=1 ns=%llu error=%lld\n", now, tid);
            }
        }
    }
    if (!report_ns || now < report_ns || now - report_ns >= 1000000000ULL)
    {
        report_ns = now;
        report(now);
    }
}
