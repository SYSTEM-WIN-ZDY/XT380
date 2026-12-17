"""Execute production interval accounting and the read-only observer lifecycle."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <ps2/status_probe.h>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>
static uint64_t clock_ns = 1, clock_calls;
static unsigned port_reads, sleeps;
static bool inject_read;
static std::string output;
static unsigned serial_messages;
void write_serial_fmt(const char *, ...) { ++serial_messages; }
struct Worker { void (*entry)(void *); void *argument; };
static std::vector<Worker> workers;
static void (*clock_hook)();
uint64_t nanoTime()
{
    ++clock_calls; const auto result = clock_ns += 1000;
    if (clock_hook) { const auto callback = clock_hook; clock_hook = nullptr; callback(); }
    return result;
}
uint8_t inb(uint16_t port)
{
    assert(port == 0x64); // Data-port access is a test failure.
    if (++port_reads == 5 && inject_read)
    { ps2_status_read_begin(); ps2_status_read_end(12, 999); }
    return 0x21;
}
size_t create_kernel_worker(void *entry, void *argument, const char *)
{
    workers.push_back({reinterpret_cast<void (*)(void *)>(entry), argument});
    return workers.size() - 1;
}
void scheduler_sleep_ns(uint64_t ns)
{
    assert(ns == 1000000 || ns == 4000000);
    clock_ns += ++sleeps == 20 ? 90000000000ULL : 4000000ULL;
}
void graphics_diagnostics_printf(const char *format, ...)
{
    char bytes[2048]; va_list args; va_start(args, format);
    const int count = vsnprintf(bytes, sizeof(bytes), format, args); va_end(args);
    assert(count > 0 && count < int(sizeof(bytes))); output += bytes;
}
#include "graphics/ps2_status_probe.cpp"

static Ps2StatusSample point(uint64_t seq, uint64_t ms, uint8_t status = 0x21)
{
    Ps2StatusSample row{}; row.sequence = seq; row.begin_ns = ms * 1000000;
    row.end_ns = row.begin_ns + 1000; row.cpu = 1; row.irq_cpu = 0;
    row.epoch_before = row.epoch_after = 2; row.irq12_reads = 1; row.status = status;
    return row;
}

static void intervals_test()
{
    ps2::StatusIntervals p;
    for (unsigned i = 0; i < 20; ++i) p.observe(point(i+1, i*4));
    assert(p.aux == 20 && p.valid == 20 && !p.unknown);
    assert(p.longest[1].samples == 20 && p.longest[1].end_ns - p.longest[1].begin_ns == 76001000);
    // A scheduling hole must split the pending-data evidence.
    p.observe(point(21, 176));
    assert(p.unobserved_ns == 99999000 && p.longest[1].samples == 20);
    p.next_report(); p.observe(point(22, 180));
    assert(p.samples == 1 && p.longest[1].samples == 2);
    assert(p.longest[1].end_ns - p.longest[1].begin_ns == 4001000);
    // Identical status bits with a data read in between are different bytes.
    auto row = point(23, 184); row.epoch_before = row.epoch_after = 4; row.irq12_reads = 2;
    p.observe(row); assert(p.longest[1].samples == 2);
    row = point(24,188); row.busy_after = 1; p.observe(row);
    row = point(25,192); row.epoch_after = 4; p.observe(row);
    row = point(26,196); row.cpu = 0; p.observe(row);
    row = point(27,200); row.end_ns += 1000000; p.observe(row);
    row = point(28,204); row.status |= 0x80; p.observe(row);
    row = point(29,208); row.end_ns = row.begin_ns - 1; p.observe(row);
    assert(p.unknown == 6 && p.errors == 1 && p.invalid_clock == 1);
    // Missing sample identities break spans even with a small time difference.
    ps2::StatusIntervals q;
    q.observe(point(1,0,0)); q.observe(point(3,4,0)); q.observe(point(4,8,0));
    assert(q.empty == 3 && q.longest[0].samples == 2 && q.unobserved_ns == 3999000);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const std::string scenario = argv[1];
    if (scenario == "intervals") intervals_test();
    else if (scenario == "worker")
    {
        ps2_status_service(1, true); assert(workers.empty()); // No receiving CPU known yet.
        const auto clocks = clock_calls;
        ps2_status_read_begin(); ps2_status_read_begin();
        ps2_status_read_end(1, 999); ps2_status_read_end(12, 999);
        assert(!readers && read_epoch == 4 && irq12_reads == 1);
        assert(clock_calls == clocks && port_reads == 0);
        ps2_status_service(2, false); assert(workers.empty());
        ps2_status_service(2, true); assert(workers.size() == 1);
        inject_read = true; workers[0].entry(workers[0].argument);
        assert(done && selected == 1 && port_reads == 20);
        ps2_status_service(clock_ns, true);
        assert(output.find("PS2_PORT_DONE") != std::string::npos);
        assert(output.find("samples=20 valid=19 empty=0 aux=19 keys=0 unknown=1") != std::string::npos);
        assert(output.find("kind=2") != std::string::npos);
        const auto size = output.size();
        ps2_status_service(clock_ns + 2000000000ULL, true); assert(output.size() == size);
        puts(output.c_str());
    }
    else if (scenario == "ring")
    {
        for (unsigned i = 0; i < Capacity; ++i) assert(push(point(0, i)));
        assert(!push(point(0,0)) && lost == 1);
        Ps2StatusSample row{};
        for (unsigned i = 0; i < Capacity; ++i) { assert(pop(row)); assert(row.sequence == i+1); }
        assert(!pop(row));
    }
    else if (scenario == "unavailable")
    {
        ps2_status_read_begin(); ps2_status_read_end(12, 0);
        for (unsigned i = 0; i < Workers; ++i)
        {
            ps2_status_service(i+1, true);
            assert(workers.size() == i+1);
            slots[i].cpu = 0; slots[i].started = 1;
        }
        ps2_status_service(10, true);
        assert(selected == Unavailable && !port_reads && output.find("PS2_PORT_UNAVAILABLE") != std::string::npos);
    }
    else if (scenario == "late-worker")
    {
        ps2_status_read_begin(); ps2_status_read_end(12, 999);
        assert(close_selection());
        try_select_worker(0, 1);
        assert(selected == Unavailable && !port_reads);
        workers.push_back({observer, &slots[0]});
        workers[0].entry(workers[0].argument);
        assert(selected == Unavailable && !port_reads);
    }
    else if (scenario == "selected-worker")
    {
        ps2_status_read_begin(); ps2_status_read_end(12, 999);
        try_select_worker(3, 1);
        assert(selected == 4 && !close_selection());
        ps2_status_service(1, true);
        assert(output.find("UNAVAILABLE") == std::string::npos);
    }
    else if (scenario == "late-done")
    {
        selected = 1; slots[0].cpu = 1; irq_cpu = 0;
        clock_ns = 1000000; observation_begin_ns = 1;
        const auto row = point(0, 0); last_sample_ns = row.end_ns;
        assert(push(row));
        clock_hook = [] { observation_end_ns = clock_ns + 500; clock_ns += 1000; done = 1; };
        report(1);
        const auto at = output.find("PS2_PORT_DONE schema=1 ns=");
        assert(at != std::string::npos);
        unsigned long long stamp;
        assert(sscanf(output.c_str() + at, "PS2_PORT_DONE schema=1 ns=%llu", &stamp) == 1);
        assert(stamp >= observation_end_ns);
    }
    else assert(false);
    puts("PASS status coverage, unknown intervals, IRQ epochs and bounded read-only worker");
}
'''


class StatusProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix='xj380-ps2-port-')
        cls.work = Path(cls.temporary.name)
        for name, body in {
            'proto.hpp': '#pragma once\n#include <stdint.h>\nuint64_t nanoTime();\nuint8_t inb(uint16_t);\nvoid write_serial_fmt(const char *, ...);\n',
            'task/kernel_worker.h': '#pragma once\n__SIZE_TYPE__ create_kernel_worker(void *,void *,const char *);\n',
            'task/scheduler.h': '#pragma once\n#include <stdint.h>\nvoid scheduler_sleep_ns(uint64_t);\n',
        }.items():
            path = cls.work / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(body)
        (cls.work / 'test.cpp').write_text(HARNESS)
        cls.binary = cls.work / 'test'
        subprocess.run(['g++', '-std=c++17', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
                        '-I', str(cls.work), '-I', str(ROOT), '-idirafter', str(ROOT / 'include'),
                        str(cls.work / 'test.cpp'), '-o', str(cls.binary)], check=True, timeout=60)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def run_case(self, name):
        subprocess.run([self.binary, name], check=True, timeout=30,
                       env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0', 'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_intervals_and_unobserved_gaps(self): self.run_case('intervals')
    def test_readonly_observer_and_irq_interleaving(self): self.run_case('worker')
    def test_bounded_ring_loss(self): self.run_case('ring')
    def test_no_independent_cpu_is_explicit(self): self.run_case('unavailable')
    def test_late_worker_cannot_revive_unavailable_probe(self): self.run_case('late-worker')
    def test_last_eligible_worker_wins_over_exhaustion(self): self.run_case('selected-worker')
    def test_completion_timestamp_follows_racing_worker_exit(self): self.run_case('late-done')


if __name__ == '__main__':
    unittest.main()
