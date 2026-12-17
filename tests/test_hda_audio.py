"""Exercise real HDA shared-output state with emulated MMIO and DMA allocation."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class HdaAudioTests(unittest.TestCase):
    def test_unused_pins_and_connection_bounds(self):
        source = (ROOT / "OpenXJ380/driver/hda/hda.cpp").read_text()
        program = r'''
#include <cassert>
#include <cstdint>
static uint32_t capabilities = 0x10, config, connections = 1, list = 2;
static unsigned reads;
static void write_serial_fmt(const char *, ...) {}
static uint32_t hda_verb(uint32_t, uint32_t node, uint32_t verb, uint32_t parameter)
{
    assert(node != 0);
    if (verb == 0xf02) { ++reads; return list; }
    if (verb == 0xf1c) return config;
    assert(verb == 0xf00);
    return parameter == 0x0c ? capabilities : connections;
}
''' + function(source, "static bool hda_output_pin_usable(") + "\n" + function(
            source, "uint16_t hda_get_connection_list_entry(") + r'''
int main()
{
    assert(hda_output_pin_usable(0, 20));
    connections = 0; // VMware exposes unused pins with default config zero.
    assert(!hda_output_pin_usable(0, 31));
    assert(hda_get_connection_list_entry(0, 31, 0) == 0 && !reads);
    connections = 1; config = 1U << 30;
    assert(!hda_output_pin_usable(0, 20)); // Explicitly disconnected jack.
    config = 0; capabilities = 1U << 5;
    assert(!hda_output_pin_usable(0, 24)); // Input-only pin.
    capabilities = 0xffffffff;
    assert(!hda_output_pin_usable(0, 20));
    capabilities = 0x10; connections = 1;
    assert(hda_get_connection_list_entry(0, 20, 0) == 2 && reads == 1);
    assert(hda_get_connection_list_entry(0, 20, 1) == 0 && reads == 1);
    connections = 0x82; list = 0x00030002;
    assert(hda_get_connection_list_entry(0, 20, 1) == 3);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-hda-pins-") as directory:
            work = Path(directory)
            (work / "pins.cpp").write_text(program)
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", str(work / "pins.cpp"),
                            "-o", str(work / "pins")], check=True)
            subprocess.run([str(work / "pins")], check=True)

    def test_idle_fault_restart_and_dma_lifetime(self):
        source = (ROOT / "OpenXJ380/driver/hda/hda.cpp").read_text()
        fields = source[source.index("static spin_t audio_dma_lock"):source.index("static constexpr uint32_t HDA_WAIT_STEP_US")]
        functions = "\n".join(function(source, marker) for marker in (
            "static void hda_audio_interrupt()\n{", "int hda_audio_start()", "void hda_audio_stop()",
            "int hda_audio_progress(", "int hda_audio_refill(", "void hda_audio_abort()",
        ))
        program = r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <cstdio>
#define HDA_AUDIO_PERIODS 8U
#define HDA_BUF_SIZE 4096
struct spin_t { bool held; };
#define SPIN_INIT {}
static unsigned spin_depth;
static void spin_lock(spin_t *lock) { assert(!lock->held); lock->held = true; ++spin_depth; }
static void spin_unlock(spin_t *lock) { assert(lock->held); lock->held = false; --spin_depth; }
static uint64_t clock_ns = 1;
static uint64_t nanoTime() { return clock_ns; }
static uintptr_t hda_output_base = 0x1000;
static uint8_t control, status;
static uint32_t position;
static bool available = true, fail_allocation, fail_program;
static unsigned allocations;
static uint8_t dma[HDA_BUF_SIZE * HDA_AUDIO_PERIODS];
struct Sound { bool is_using; };
static Sound sound;
static Sound *snd = &sound;
static uint8_t mem_get8(uintptr_t address)
{ assert(address == hda_output_base || address == hda_output_base + 3); return address == hda_output_base ? control : status; }
static uint32_t mem_get32(uintptr_t address) { assert(address == hda_output_base + 4); return position; }
static void mem_set8(uintptr_t address, uint8_t value)
{ assert(address == hda_output_base + 3); status &= ~value; }
static void hda_stop() { control = 0; }
static bool hda_audio_available() { return available; }
static unsigned serial_messages;
static void write_serial_fmt(const char *, ...) { assert(!spin_depth); ++serial_messages; }
''' + fields + r'''
static void *hda_alloc_dma32(size_t size, uint64_t *physical)
{
    assert(!spin_depth && size == sizeof(dma));
    if (fail_allocation) return nullptr;
    ++allocations; *physical = 0x100000;
    return dma;
}
static void hda_program_pcm(void *buffer, uint32_t bytes, uint32_t rate, uint32_t channels,
                            uint32_t bits, unsigned periods)
{
    assert(!spin_depth && buffer == dma && bytes == HDA_BUF_SIZE && rate == 48000 && channels == 2 &&
           bits == 16 && periods == HDA_AUDIO_PERIODS);
    for (auto byte : dma) assert(byte == 0);
    // Programming can sleep for longer than a ring. A stale BCIS during this
    // phase must be acknowledged without marking the new session failed.
    clock_ns += 2000000000ULL;
    status = 4; position = 0;
    hda_audio_interrupt();
    assert(!status && !audio_failed);
    audio_poll_time = audio_progress_time = clock_ns;
    control = fail_program ? 0 : 2;
}
''' + functions + r'''
int main()
{
    available = false;
    assert(hda_audio_start() == -ENODEV && !allocations);
    available = true; snd->is_using = true;
    assert(hda_audio_start() == -EBUSY && !allocations);
    snd->is_using = false; fail_allocation = true;
    assert(hda_audio_start() == -ENOMEM && !audio_starting && !audio_running);
    fail_allocation = false;
    assert(hda_audio_start() == 0 && audio_running && allocations == 1);
    assert(hda_audio_start() == -EBUSY);
    clock_ns += 22000000ULL; position = HDA_BUF_SIZE; status = 4;
    uint64_t completed = 0;
    assert(hda_audio_progress(&completed) == 0 && completed == 1 && !audio_ready[0]);
    // The DMA position may advance after BCIS is acknowledged but before its
    // position read. The next observation can carry a completion flag for a
    // boundary already counted; it is not another whole-ring lapse.
    clock_ns += 1000000ULL; status = 4;
    assert(hda_audio_progress(&completed) == 0 && completed == 1 && audio_running);
    // SDL/PulseAudio may stop requesting DMA for longer than 160 ms. Frequent
    // observations prove there was no hidden wrap; do not fabricate progress.
    for (unsigned i = 0; i < 12; ++i)
    {
        clock_ns += 20000000ULL;
        assert(hda_audio_progress(&completed) == 0 && completed == 1);
    }
    clock_ns += 20000000ULL; position += 128;
    assert(hda_audio_progress(&completed) == 0 && completed == 1);
    // A position advance remains authoritative if an overlapping BCIS was
    // cleared by the previous observation or has not yet reached the CPU.
    clock_ns += 20000000ULL; position = HDA_BUF_SIZE * 2; status = 0;
    assert(hda_audio_progress(&completed) == 0 && completed == 2);
    int16_t pcm[HDA_BUF_SIZE / 2];
    for (auto &sample : pcm) sample = 777;
    assert(hda_audio_refill(1, pcm) == 0 && audio_ready[0]);
    hda_audio_stop();
    assert(hda_audio_start() == 0);
    for (unsigned i = 1; i <= HDA_AUDIO_PERIODS; ++i)
    {
        clock_ns += 22000000ULL;
        position = HDA_BUF_SIZE * i; // Last snapshot is CBL, as VMware reports.
        status = 4;
        assert(hda_audio_progress(&completed) == 0 && completed == i);
        assert(hda_audio_refill(i, pcm) == 0);
    }
    clock_ns += 1000000ULL; position = 0; status = 4;
    assert(hda_audio_progress(&completed) == 0 && completed == HDA_AUDIO_PERIODS);
    clock_ns += 1000000ULL; position = sizeof(dma) + 4;
    assert(hda_audio_progress(&completed) == -EIO); // Still reject invalid positions.
    hda_audio_stop();
    assert(!audio_running && !control && hda_audio_progress(&completed) == -EIO);
    assert(hda_audio_refill(1, pcm) == -EIO);
    assert(hda_audio_start() == 0 && allocations == 1 && audio_sequence == 0);
    clock_ns += 22000000ULL; position = HDA_BUF_SIZE; status = 4;
    assert(hda_audio_progress(&completed) == 0 && completed == 1);
    // An active whole-ring scheduling lapse still fails closed.
    clock_ns += 200000000ULL; status = 0;
    assert(hda_audio_progress(&completed) == -EIO && audio_failed && !audio_running && !control);
    assert(hda_audio_start() == 0 && allocations == 1 && !audio_failed);
    // A genuinely non-moving controller still has a bounded I/O timeout,
    // independently of the much shorter bound for missed position samples.
    for (unsigned i = 0; i < 100; ++i)
    {
        clock_ns += 50000000ULL;
        assert(hda_audio_progress(&completed) == 0 && completed == 0);
    }
    clock_ns += 1000000ULL;
    assert(hda_audio_progress(&completed) == -EIO && audio_failed);
    assert(hda_audio_start() == 0);
    status = 0x10;
    unsigned before = serial_messages;
    hda_audio_interrupt();
    assert(audio_failed && serial_messages == before); // IRQ only records the failure.
    assert(hda_audio_progress(&completed) == -EIO && serial_messages == before + 1);
    assert(hda_audio_progress(&completed) == -EIO && serial_messages == before + 1);
    assert(hda_audio_start() == 0);
    hda_audio_abort();
    fail_program = true;
    assert(hda_audio_start() == -EIO && !audio_starting && !audio_running);
    fail_program = false;
    assert(hda_audio_start() == 0 && allocations == 1 && !audio_failed);
    hda_audio_stop();
    assert(!spin_depth);
    puts("HDA idle/restart, stale reset IRQ, zeroed DMA reuse and active loss checks passed");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-hda-audio-") as directory:
            work = Path(directory)
            source = work / "hda.cpp"
            source.write_text(program)
            binary = work / "hda"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", str(source), "-o", str(binary)],
                           check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
