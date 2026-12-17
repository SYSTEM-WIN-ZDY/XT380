"""Exercise the production legacy-driver DMA ring without virtual hardware."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class AudioRingTests(unittest.TestCase):
    def test_dma_retirement_deadlines_restart_and_stall(self):
        with tempfile.TemporaryDirectory(prefix="xj380-audio-ring-") as directory:
            work = Path(directory)
            (work / "audio_backend.h").write_bytes((ROOT / "include/audio_backend.h").read_bytes())
            (work / "proto.hpp").write_text(r'''
#pragma once
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
struct spin_t { bool held; };
#define SPIN_INIT {}
#define PAGE_SIZE 4096
static unsigned locked, allocations;
static uint64_t clock_ns = 1;
static uint8_t storage[32768];
static bool fail_allocation;
static uint64_t nanoTime() { return clock_ns; }
static void spin_lock(spin_t *p) { assert(!p->held); p->held = true; ++locked; }
static void spin_unlock(spin_t *p) { assert(p->held); p->held = false; --locked; }
static uint64_t alloc_frames_dma32(size_t n)
{
    assert(!locked && n == sizeof(storage) / PAGE_SIZE);
    ++allocations;
    return fail_allocation ? 0 : 0x100000;
}
static void *phys_to_virt(uint64_t p) { assert(p == 0x100000); return storage; }
''')
            (work / "test.cpp").write_text('#include <initializer_list>\n#include "' + str(ROOT / "OpenXJ380/driver/audio/pcm_ring.h") + '"\n' + r'''
static bool observe(PcmRing &ring, unsigned offset, uint64_t advance = 1000000)
{
    clock_ns += advance;
    spin_lock(&ring.lock);
    bool result = ring.observe(offset);
    spin_unlock(&ring.lock);
    return result;
}
int main()
{
    PcmRing ring;
    fail_allocation = true;
    assert(!ring.allocate());
    fail_allocation = false;
    assert(ring.allocate());
    int16_t pcm[PcmRing::bytes / 2];
    for (auto &value : pcm) value = 1234;
    for (unsigned rate : {44100U, 48000U})
    {
        ring.reset(rate);
        assert(observe(ring, PcmRing::bytes - 4) && ring.sequence == 0);
        assert(ring.refill(0, pcm) == -EIO && ring.refill(1, pcm) == -EIO);
        for (unsigned n = 1; n <= 30; ++n)
        {
            assert(observe(ring, (n % AUDIO_OUTPUT_PERIODS) * PcmRing::bytes));
            assert(ring.sequence == n);
            assert(ring.refill(n, pcm) == 0);
        }
        // Never fabricate a wrap when the worker misses an entire ring.
        uint64_t previous = ring.sequence;
        assert(!observe(ring, ring.position, 200000000));
        assert(ring.sequence == previous);
        ring.failed = true; ring.running = false;
        assert(ring.refill(previous, pcm) == -EIO);
    }
    unsigned before = allocations;
    assert(ring.allocate() && allocations == before); // Retain physical DMA storage.
    for (auto value : storage) assert(!value);         // No old-session replay.
    ring.reset(48000);
    for (unsigned n = 1; n < AUDIO_OUTPUT_PERIODS; ++n)
        assert(observe(ring, n * PcmRing::bytes));
    // No refills: entering unprepared slot zero must fail, not count new PCM.
    assert(!observe(ring, 0) && ring.sequence == AUDIO_OUTPUT_PERIODS - 1);
    ring.reset(48000);
    for (unsigned i = 0; i < 100; ++i) assert(observe(ring, 0, 50000000));
    assert(!observe(ring, 0, 1000000)); // Five-second non-moving controller timeout.
    ring.reset(48000);
    assert(!observe(ring, PcmRing::total));
}
''')
            source = work / "test.cpp"
            binary = work / "test"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-pie", "-no-pie", "-I", str(work), str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


if __name__ == "__main__":
    unittest.main()
