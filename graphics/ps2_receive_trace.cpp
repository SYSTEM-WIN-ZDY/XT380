#include <ps2/receive_trace.h>
#include <graphics/diagnostic_log.h>
#include <graphics/cadence_policy.h>
#include <proto.hpp>

namespace {
Ps2ReceiveRing ring;
uint64_t counter()
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return uint64_t(hi) << 32 | lo;
}
}

Ps2ReceiveSample ps2_receive_begin(uint8_t irq, uint8_t status, uint8_t byte, uint8_t phase, bool vmware)
{
    Ps2ReceiveSample sample{};
    sample.begin_tsc = counter();
    sample.begin_ns = nanoTime();
    sample.sequence = ring.next_sequence();
    // The shipped USB kernel does not export get_current_cpu. CPUID is local,
    // requires no new module ABI and identifies the 6300U's xAPIC receive CPU.
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1U), "c"(0U));
    sample.cpu = ebx >> 24;
    sample.irq = irq;
    sample.status = status;
    // Never retain a keyboard byte, including misrouted keyboard data on IRQ12.
    sample.byte = (status & 0x21U) == 0x21U ? byte : 0;
    sample.phase_before = phase;
    sample.vmware = vmware;
    const uint64_t identity = graphics_cadence_policy_identity();
    sample.policy = identity & 1U;
    sample.policy_epoch = identity >> 1;
    return sample;
}

void ps2_receive_end(Ps2ReceiveSample sample, uint8_t phase, bool complete, uint64_t input_sequence)
{
    sample.phase_after = phase;
    sample.complete = complete;
    sample.input_sequence = input_sequence;
    sample.end_ns = nanoTime();
    sample.end_tsc = counter();
    ring.push(sample);
}

void ps2_receive_report(uint64_t now)
{
    static uint64_t previous_ns, epoch;
    if (now >= previous_ns && now - previous_ns < 1000000000ULL) return;
    previous_ns = now;
    // Per-second complete counters plus bounded witnesses. Detail samples are
    // explicitly selected by gaps; never treat their distribution as all IRQs.
    uint64_t irqs[2]{}, aux = 0, empty = 0, wrong = 0, errors = 0, rejected = 0, completed = 0;
    uint64_t first = 0, last = 0, invalid = 0, gap_max = 0, packets_gap_max = 0, handler_max = 0;
    uint64_t hist[2][6]{}, packet_hist[2][6]{}, policy_bytes[2]{}, policy_packets[2]{};
    static Ps2ReceiveSample last_byte{}, last_packet{};
    Ps2ReceiveSample witnesses[8]{}, priors[8]{}, row{};
    uint64_t scores[8]{};
    unsigned kinds[8]{};
    unsigned details = 0;
    const auto bin = [](uint64_t ns) -> unsigned {
        return ns < 1000000 ? 0 : ns < 10000000 ? 1 : ns < 30000000 ? 2 : ns < 60000000 ? 3 : ns < 100000000 ? 4 : 5;
    };
    for (unsigned i = 0; i < Ps2ReceiveRing::Capacity && ring.pop(row); ++i)
    {
        if (!first || row.sequence < first) first = row.sequence;
        if (row.sequence > last) last = row.sequence;
        ++irqs[row.irq == 12];
        empty += !(row.status & 1);
        wrong += (row.irq == 12) != bool(row.status & 0x20);
        errors += bool(row.status & 0xc0);
        const bool valid_aux = (row.status & 0x21) == 0x21;
        aux += valid_aux;
        if (row.policy < 2)
        {
            policy_bytes[row.policy] += valid_aux;
            policy_packets[row.policy] += row.complete;
        }
        rejected += row.irq == 12 && valid_aux && !row.vmware && row.phase_before == 1 && row.phase_after == 1 && !row.complete;
        completed += row.complete;
        if (row.end_ns < row.begin_ns || row.end_tsc < row.begin_tsc) ++invalid;
        else if (handler_max < row.end_ns - row.begin_ns) handler_max = row.end_ns - row.begin_ns;
        uint64_t gap = 0, packet_gap = 0;
        const auto prior_byte = last_byte, prior_packet = last_packet;
        if (valid_aux)
        {
            if (row.policy < 2 && last_byte.sequence && row.sequence == last_byte.sequence + 1 && row.policy == last_byte.policy && row.policy_epoch == last_byte.policy_epoch &&
                row.cpu == last_byte.cpu && row.begin_ns >= last_byte.begin_ns)
            {
                gap = row.begin_ns - last_byte.begin_ns;
                ++hist[row.policy][bin(gap)];
                if (gap_max < gap) gap_max = gap;
            }
            last_byte = row;
        }
        if (row.complete)
        {
            if (row.policy < 2 && last_packet.sequence && row.sequence > last_packet.sequence &&
                row.policy == last_packet.policy && row.policy_epoch == last_packet.policy_epoch && row.cpu == last_packet.cpu && row.begin_ns >= last_packet.begin_ns)
            {
                packet_gap = row.begin_ns - last_packet.begin_ns;
                ++packet_hist[row.policy][bin(packet_gap)];
                if (packets_gap_max < packet_gap) packets_gap_max = packet_gap;
            }
            last_packet = row;
        }
        const uint64_t score = gap > packet_gap ? gap : packet_gap;
        unsigned at = details;
        if (details == 8)
        {
            at = 0;
            for (unsigned n = 1; n < 8; ++n) if (scores[n] < scores[at]) at = n;
            if (score <= scores[at]) continue;
        }
        else ++details;
        witnesses[at] = row;
        priors[at] = !score ? Ps2ReceiveSample{} : gap > packet_gap ? prior_byte : prior_packet;
        kinds[at] = !score ? 0 : gap > packet_gap ? 1 : 2;
        scores[at] = score;
    }
    const uint64_t lost = ring.take_lost();
    if (lost) last_byte = last_packet = {};
    if (!first && !lost) return;
    const uint64_t report = ++epoch;
    graphics_diagnostics_printf("PS2_RX schema=1 report=%llu first=%llu last=%llu produced=%llu irq1=%llu irq12=%llu aux=%llu empty=%llu wrong=%llu errors=%llu rejected=%llu packets=%llu byte_gap_max_ns=%llu packet_gap_max_ns=%llu handler_max_ns=%llu lost=%llu invalid=%llu details=%u\n",
        report, first, last, ring.produced(), irqs[0], irqs[1], aux, empty, wrong, errors, rejected, completed,
        gap_max, packets_gap_max, handler_max, lost, invalid, details);
    for (unsigned p = 0; p < 2; ++p)
        graphics_diagnostics_printf("PS2_HIST report=%llu policy=%u bytes=%llu packets=%llu unit=ns limits=1000000,10000000,30000000,60000000,100000000 byte=%llu,%llu,%llu,%llu,%llu,%llu packet=%llu,%llu,%llu,%llu,%llu,%llu\n",
            report, p, policy_bytes[p], policy_packets[p], hist[p][0],hist[p][1],hist[p][2],hist[p][3],hist[p][4],hist[p][5],
            packet_hist[p][0],packet_hist[p][1],packet_hist[p][2],packet_hist[p][3],packet_hist[p][4],packet_hist[p][5]);
    for (unsigned i = 0; i < details; ++i)
    {
        const auto &r = witnesses[i];
        const auto &prior = priors[i];
        graphics_diagnostics_printf("PS2_BYTE report=%llu seq=%llu irq=%u cpu=%u status=%u byte=%u phase=%u next=%u complete=%u input_seq=%llu policy=%u epoch=%llu begin_ns=%llu end_ns=%llu begin_tsc=%llu end_tsc=%llu vmware=%u prior_seq=%llu prior_ns=%llu prior_tsc=%llu prior_cpu=%u prior_policy=%u prior_epoch=%llu gap_kind=%u gap_ns=%llu\n",
            report,r.sequence,r.irq,r.cpu,r.status,r.byte,r.phase_before,r.phase_after,r.complete,r.input_sequence,r.policy,r.policy_epoch,
            r.begin_ns,r.end_ns,r.begin_tsc,r.end_tsc,r.vmware,prior.sequence,prior.begin_ns,prior.begin_tsc,prior.cpu,prior.policy,prior.policy_epoch,kinds[i],scores[i]);
    }
    graphics_diagnostics_printf("PS2_RX_END report=%llu details=%u lost=%llu\n",report,details,lost);
}
