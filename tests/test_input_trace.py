"""Same-event diagnostic correlation, bounded loss, SPSC publication and reports."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from analyze_input_trace import analyze

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class InputTraceTests(unittest.TestCase):
    def test_trace_ring_has_only_the_single_input_owner_consumer(self):
        source = (ROOT / 'kmod/graphics/graphics.cpp').read_text()
        self.assertNotIn('graphics_report_input_trace();', function(
            source, 'static void graphics_report_input_timing()'))
        self.assertIn('graphics_report_input_trace();', function(
            source, 'static void graphics_process_pending_mouse()'))
        poll = function(source, 'static void graphics_worker_poll_wait(bool input_batch_full)')
        self.assertIn('if (graphics_gpu_is_worker()) graphics_report_input_timing();', poll)

    def test_analysis_rejects_loss_duplicates_and_bad_timestamps(self):
        text = ('INPUT_TRACE schema=2 report=1 pointers=1 keys=10 coalesced=0 canceled=0 '
                'capture_to_service_max_us=0 details=1 dropped=0 invalid=0\n'
                'INPUT_POINTER report=1 seq=1 batch_last=1 source=0 capture_ns=100 publish_start_ns=110 '
                'dequeue_ns=200 applied_ns=300 service_begin_ns=400 service_end_ns=600 '
                'native_begin_ns=410 native_end_ns=500 attempted=1 status=0 visible=1 canceled=0\n')
        result = analyze(text)
        self.assertEqual(result['status'], 'PASS')
        self.assertFalse(result['complete_log_proven'])
        self.assertIn('may still be truncated', result['eof_note'])
        self.assertEqual(result['events'][0]['durations_ns']['dispatch'], 100)
        self.assertEqual(result['events'][0]['durations_ns']['native_call'], 90)
        self.assertEqual(result['key_reports'], 10)
        for broken in (text.replace('dropped=0', 'dropped=1'),
                       text.replace('dequeue_ns=200', 'dequeue_ns=90'),
                       text.replace('native_end_ns=500', 'native_end_ns=700'),
                       text.replace('attempted=1', 'attempted=0'),
                       text.replace('details=1', 'details=2'),
                       text.replace('pointers=1', 'pointers=2'),
                       text.replace('report=1', 'report=2'),
                       text.replace('capture_to_service_max_us=0', 'capture_to_service_max_us=2'),
                       text.replace('INPUT_POINTER report=1', 'INPUT_POINTER report=2'),
                       text.splitlines()[0] + '\n',
                       text + text.splitlines()[1] + '\n'):
            self.assertEqual(analyze(broken)['status'], 'INCOMPLETE')

    def run_cpp(self, source):
        with tempfile.TemporaryDirectory(prefix='xj380-input-trace-', dir='/tmp') as temporary:
            work = Path(temporary)
            cpp, binary = work / 'test.cpp', work / 'test'
            cpp.write_text('''#include <graphics/input_trace.h>
#include <cassert>
#include <thread>
#include <atomic>
#include <cstdarg>
#include <cstdio>
[[maybe_unused]] static bool cadence_desktop_ready = false;
[[maybe_unused]] static void graphics_cadence_service(uint64_t, bool) {}
[[maybe_unused]] static void ps2_receive_report(uint64_t) {}
[[maybe_unused]] static void ps2_status_service(uint64_t, bool) {}
static GraphicsRawInput event(uint64_t seq, GraphicsRawInputKind kind = GraphicsRawInputKind::Mouse)
{
    GraphicsRawInput value{};
    value.sequence = seq; value.kind = kind; value.source = seq % 2;
    value.timestamp_ns = seq * 1000; value.queued_ns = seq * 1000 + 10;
    return value;
}
''' + source)
            subprocess.run(['g++', '-std=c++17', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
                            '-idirafter', str(ROOT / 'include'), str(cpp), '-o', str(binary)],
                           check=True, timeout=60)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30,
                                    env={**os.environ, 'ASAN_OPTIONS': os.environ.get('ASAN_OPTIONS', 'detect_leaks=1'),
                                         'UBSAN_OPTIONS': 'halt_on_error=1'})
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            return result.stdout

    def test_events_coalescing_security_and_overflow(self):
        self.run_cpp(r'''
int main()
{
    gpu::InputTrace trace;
    gpu::InputTrace::Sample sample{};
    assert(!trace.pop(nullptr) && !trace.pop(&sample));
    trace.dequeued(event(1), 1100); trace.applied(1, 1200);
    trace.dequeued(event(8), 1300); trace.applied(8, 1400);
    trace.dequeued(event(2, GraphicsRawInputKind::Key), 2100); trace.applied(2, 2200);
    trace.dequeued(event(3, GraphicsRawInputKind::Resync), 3100);
    trace.dequeued(event(4), 4100); trace.applied(4, 4200);
    trace.cursor_serviced(5000, 6000, {5100, 5200, -8, true, false});
    assert(trace.pop(&sample) && !sample.kind && sample.sequence == 2 && !sample.service_end_ns);
    assert(trace.pop(&sample) && sample.sequence == 1 && sample.canceled && sample.batch_last_sequence == 4);
    assert(sample.capture_ns == 1000 && sample.publish_start_ns == 1010 && sample.dequeue_ns == 1100);
    assert(sample.applied_ns == 1200 && sample.service_begin_ns == 5000 && sample.service_end_ns == 6000);
    assert(sample.native.attempted && sample.native.status == -8 && sample.native.end_ns == 5200);
    assert(trace.pop(&sample) && sample.sequence == 8 && sample.canceled && sample.applied_ns == 1400);
    assert(trace.pop(&sample) && sample.sequence == 4 && !sample.canceled && sample.source == 0);
    assert(!trace.pop(&sample));
    constexpr uint64_t sample_count = gpu::InputTrace::Capacity + 100;
    for (uint64_t i = 1; i <= sample_count; ++i)
    {
        trace.dequeued(event(i), i * 1000 + 20); trace.applied(i, i * 1000 + 30);
        trace.cursor_serviced(i * 1000 + 40, i * 1000 + 50, {});
    }
    assert(trace.take_dropped() == sample_count - trace.Capacity && trace.take_dropped() == 0);
    for (uint64_t i = 1; i <= trace.Capacity; ++i)
        assert(trace.pop(&sample) && sample.sequence == i && !sample.native.attempted);
    assert(!trace.pop(&sample));
    for (uint64_t i = 1; i <= 65; ++i) { trace.dequeued(event(i), i * 1000 + 20); trace.applied(i, i * 1000 + 30); }
    trace.cursor_serviced(66000, 67000, {});
    assert(trace.take_dropped() == 1);
    for (uint64_t i = 1; i <= 64; ++i)
        assert(trace.pop(&sample) && sample.sequence == i && sample.batch_last_sequence == 65);
    assert(!trace.pop(&sample));
}
''')

    def test_concurrent_reader_sees_complete_samples(self):
        self.run_cpp(r'''
int main()
{
    gpu::InputTrace trace;
    constexpr unsigned count = 100000;
    std::atomic<bool> done{false};
    std::thread input([&] {
        for (uint64_t i = 1; i <= count; ++i)
        {
            trace.dequeued(event(i), i * 1000 + 20); trace.applied(i, i * 1000 + 30);
            trace.cursor_serviced(i * 1000 + 40, i * 1000 + 50, {i * 1000 + 41, i * 1000 + 49, 0, true, true});
        }
        done.store(true, std::memory_order_release);
    });
    uint64_t seen = 0, previous = 0;
    gpu::InputTrace::Sample s{};
    for (;;)
    {
        if (!trace.pop(&s))
        {
            if (!done.load(std::memory_order_acquire)) continue;
            if (!trace.pop(&s)) break;
        }
        assert(s.sequence > previous && s.batch_last_sequence == s.sequence);
        previous = s.sequence;
        assert(s.capture_ns == s.sequence * 1000 && s.publish_start_ns == s.capture_ns + 10);
        assert(s.dequeue_ns == s.capture_ns + 20 && s.applied_ns == s.capture_ns + 30);
        assert(s.service_begin_ns == s.capture_ns + 40 && s.service_end_ns == s.capture_ns + 50);
        assert(s.native.begin_ns == s.capture_ns + 41 && s.native.end_ns == s.capture_ns + 49);
        assert(s.native.attempted && s.native.visible && s.native.status == 0);
        ++seen;
    }
    input.join();
    assert(seen + trace.take_dropped() == count);
}
''')

    def test_report_keeps_keys_separate_and_preserves_worst_event_timestamps(self):
        report = function((ROOT / 'kmod/graphics/graphics.cpp').read_text(),
                          'static void graphics_report_input_trace()')
        output = self.run_cpp(r'''
static gpu::InputTrace input_trace;
uint64_t nanoTime() { static uint64_t now = 1000000000ULL; return now; }
static void graphics_diagnostics_printf(const char *format, ...)
{
    va_list args; va_start(args, format); vprintf(format, args); va_end(args);
}
''' + report + r'''
int main()
{
    const uint64_t durations[] {5000, 2000, 7000, 1000, 9000, 4000};
    for (uint64_t i = 1; i <= 6; ++i)
    {
        input_trace.dequeued(event(i), i * 1000 + 20);
        input_trace.applied(i, i * 1000 + 30);
        input_trace.cursor_serviced(i * 1000 + 40, i * 1000 + durations[i-1], {});
    }
    input_trace.dequeued(event(7, GraphicsRawInputKind::Key), 100000007010ULL);
    input_trace.applied(7, 100000007020ULL);
    graphics_report_input_trace();
    graphics_report_input_trace(); // Drained records cannot be counted twice.
}
''')
        rows = [dict(re.findall(r'(\w+)=(\d+)', line)) for line in output.splitlines()]
        self.assertEqual(len(rows), 5)
        self.assertEqual(rows[0]['pointers'], '6')
        self.assertEqual(rows[0]['keys'], '1')
        self.assertEqual(rows[0]['report'], '1')
        self.assertEqual(rows[0]['details'], '4')
        self.assertEqual(rows[0]['capture_to_service_max_us'], '9')
        self.assertEqual(rows[0]['pointer_queue_max_us'], '0')
        self.assertEqual(rows[0]['key_queue_max_us'], '100000000')
        self.assertEqual([int(row['seq']) for row in rows[1:]], [5, 3, 1, 6])
        for row in rows[1:]:
            self.assertEqual(int(row['capture_ns']), int(row['seq']) * 1000)
            self.assertEqual(int(row['publish_start_ns']), int(row['capture_ns']) + 10)

    def test_input_timing_report_fields_match_their_values(self):
        report = function((ROOT / 'kmod/graphics/graphics.cpp').read_text(),
                          'static void graphics_report_input_timing()')
        output = self.run_cpp(r'''
#include <graphics/input_timing.h>
static gpu::InputTiming input_timing;
static uint64_t scene_pass_max_ns = 1234000, display_service_max_ns = 2345000;
static bool graphics_input_detached = true;
static uint64_t nanoTime() { return 2000000000ULL; }
static void graphics_diagnostics_printf(const char *format, ...)
{
    va_list args; va_start(args, format); vprintf(format, args); va_end(args);
}
''' + report + r'''
int main()
{
    (void)event(1);
    input_timing.record(gpu::InputTiming::Queue, 1000, 5000);
    input_timing.record(gpu::InputTiming::Queue, 6000, 10000);
    input_timing.record(gpu::InputTiming::WindowGate, 1000, 5000);
    input_timing.record(gpu::InputTiming::CursorService, 1000, 7000);
    graphics_report_input_timing();
}
''')
        row = dict(re.findall(r'(\w+)=(-?\d+)', output))
        self.assertEqual(row, {
            'ns': '2000000000', 'events': '2', 'queue_avg_us': '4', 'queue_max_us': '4',
            'window_gate_max_us': '4', 'cursor_service_max_us': '6', 'scene_pass_max_us': '1234',
            'display_service_max_us': '2345', 'detached': '1',
        })


if __name__ == '__main__':
    unittest.main()
