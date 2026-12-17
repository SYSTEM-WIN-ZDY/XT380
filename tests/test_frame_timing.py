"""Check frame timing through coalescing, presentation, retry and failure."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class FrameTimingTests(unittest.TestCase):
    def test_coalescing_generation_and_completion(self):
        with tempfile.TemporaryDirectory(prefix="xj380-frame-time-") as directory:
            work = Path(directory)
            source = work / "timing.cpp"
            source.write_text(r'''
#include <cassert>
#include <atomic>
#include <thread>
#include <graphics/frame_timing.h>

gpu::FrameTime frame(uint64_t request, uint64_t start, uint64_t ready, bool full)
{
    gpu::FrameTime result{};
    result.request.add(request, full);
    result.started_ns = start;
    result.ready_ns = ready;
    result.full = full;
    result.width = 1920;
    result.height = 1080;
    return result;
}

int main()
{
    gpu::FrameRequestTime reordered{};
    reordered.add(200, true); reordered.add(100, true); reordered.add(300, false);
    assert(reordered.first_ns == 100 && reordered.last_ns == 300 && reordered.full_ns == 100);
    gpu::FrameTimingTracker tracker;
    gpu::FrameTime result{};
    assert(!tracker.complete(0, true, result) && !tracker.submit(1, 0));
    auto first = frame(100, 150, 240, true);
    first.request.add(120, false);
    tracker.ready(first, 7);
    assert(!tracker.submit(250, 6)); // The staged pixels are newer than this display version.
    assert(tracker.submit(280, 7));
    assert(!tracker.submit(290, 7));
    assert(tracker.complete(400, true, result));
    assert(result.request.first_ns == 100 && result.request.last_ns == 120 && result.request.full_ns == 100);
    assert(result.full && result.request.requests == 2 && result.request.full_requests == 1 && !result.failed);
    assert(result.width == 1920 && result.height == 1080);
    const uint64_t segments = gpu::FrameTimingTracker::elapsed(100, result.started_ns) +
                              gpu::FrameTimingTracker::elapsed(result.started_ns, result.ready_ns) +
                              gpu::FrameTimingTracker::elapsed(result.ready_ns, result.submitted_ns) +
                              gpu::FrameTimingTracker::elapsed(result.submitted_ns, result.completed_ns);
    assert(segments == 300 && !tracker.complete(401, true, result));

    tracker.ready(frame(10, 20, 30, true), 8);
    tracker.ready(frame(40, 50, 60, false), 9);
    assert(!tracker.submit(65, 8));
    assert(tracker.submit(70, 9));
    tracker.ready(frame(80, 90, 100, true), 10); // New ready frame while the preceding one is in flight.
    assert(!tracker.submit(105, 10));
    assert(tracker.complete(110, true, result));
    assert(result.request.first_ns == 10 && result.request.last_ns == 40 && result.request.full_ns == 10);
    assert(result.request.requests == 2 && result.coalesced == 1 && result.full && result.started_ns == 50);
    assert(tracker.submit(120, 10));
    assert(tracker.complete(140, false, result));
    assert(result.request.first_ns == 80 && result.coalesced == 0 && result.failed);

    tracker.ready(frame(0, 1, 2, true), 11); // Zero is a valid timestamp, not an inactive sentinel.
    assert(tracker.submit(3, 11) && tracker.complete(4, true, result));
    assert(result.request.requests == 1 && result.request.first_ns == 0);
    assert(gpu::FrameTimingTracker::elapsed(0, 4) == 4 && gpu::FrameTimingTracker::elapsed(8, 4) == 0);
    tracker.begin(300);
    assert(!tracker.idle(1000000, 0));
    tracker.ready(frame(300, 310, 320, true), 12);
    assert(!tracker.idle(1000000, 0));
    assert(tracker.submit(330, 12) && tracker.complete(340, true, result));
    assert(!tracker.idle(439, 100) && tracker.idle(440, 100));
    for (unsigned i = 0; i < 300; ++i) { result.id = i; tracker.record(result); }
    assert(tracker.take_dropped() == 44 && tracker.take_dropped() == 0);
    for (unsigned i = 44; i < 300; ++i) assert(tracker.pop(result) && result.id == i);
    assert(!tracker.pop(result));

    gpu::IntelBatchTimes native;
    for (unsigned i = 0; i < 256; ++i) { gpu::IntelBatchTime v{}; v.sequence = i; native.push(v); }
    gpu::IntelBatchTime v{};
    for (unsigned i = 0; i < 127; ++i) assert(native.pop(v) && v.sequence == i);
    assert(!native.pop(v) && native.take_dropped() == 129);
    constexpr uint64_t count = 20000;
    std::atomic<bool> done{false};
    std::thread producer([&] {
        for (uint64_t i = 1; i <= count; ++i)
        {
            gpu::IntelBatchTime row{};
            row.sequence = i; row.accepted_ns = i * 3; row.done_ns = i ^ 0x1234;
            native.push(row);
        }
        done.store(true, std::memory_order_release);
    });
    uint64_t read = 0, previous = 0;
    for (;;)
    {
        if (native.pop(v))
        {
            assert(v.sequence > previous && v.accepted_ns == v.sequence * 3 && v.done_ns == (v.sequence ^ 0x1234));
            previous = v.sequence; ++read;
        }
        else if (done.load(std::memory_order_acquire))
        {
            if (!native.pop(v)) break;
            assert(v.sequence > previous && v.accepted_ns == v.sequence * 3 && v.done_ns == (v.sequence ^ 0x1234));
            previous = v.sequence; ++read;
        }
    }
    producer.join();
    assert(read + native.take_dropped() == count);
}
''')
            binary = work / "timing"
            subprocess.run([
                "g++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-pthread", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(source), "-o", str(binary),
            ], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=20,
                           env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
