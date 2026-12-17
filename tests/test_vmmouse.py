"""Host-test the VMware absolute pointer protocol state machine."""

from pathlib import Path
import os
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


HARNESS = r'''
#include "driver/ps2/vmmouse.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <deque>

struct Fake {
    std::deque<uint32_t> queue;
    bool absolute = false;
    bool disabled = false;
};

static uint32_t call(void *opaque, uint32_t command, uint32_t input,
                     uint32_t *b, uint32_t *c, uint32_t *d)
{
    auto &fake = *static_cast<Fake *>(opaque);
    constexpr uint32_t get_version = 10, data = 39, status = 40, control = 41;
    constexpr uint32_t enable = 0x45414552, disable = 0x000000f5, absolute = 0x53424152;
    constexpr uint32_t version = 0x3442554a;
    if (command == get_version) {
        if (b) *b = 0x564d5868;
        return 1;
    }
    if (command == control) {
        if (input == enable) fake.queue.push_back(version);
        else if (input == absolute) fake.absolute = true;
        else if (input == disable) fake.disabled = true;
        return 0;
    }
    if (command == status) return static_cast<uint32_t>(fake.queue.size());
    if (command == data) {
        assert(input > 0 && input <= 4 && fake.queue.size() >= input);
        const uint32_t first = fake.queue.front();
        fake.queue.pop_front();
        if (input > 1 && b) { *b = fake.queue.front(); fake.queue.pop_front(); }
        if (input > 2 && c) { *c = fake.queue.front(); fake.queue.pop_front(); }
        if (input > 3 && d) { *d = fake.queue.front(); fake.queue.pop_front(); }
        return first;
    }
    return 0;
}

static void receive(void *opaque, const ps2::VMwareMouseEvent &event)
{
    auto *events = static_cast<std::deque<ps2::VMwareMouseEvent> *>(opaque);
    events->push_back(event);
}

int main()
{
    Fake fake;
    ps2::VMwareMouseProtocol protocol;
    assert(protocol.initialize(true, call, &fake));
    assert(protocol.active() && fake.absolute && !fake.disabled);
    fake.queue.push_back(0x20); // left button
    fake.queue.push_back(32768);
    fake.queue.push_back(16384);
    fake.queue.push_back(1);
    std::deque<ps2::VMwareMouseEvent> events;
    protocol.handle_byte(0x08, receive, &events);
    protocol.handle_byte(0, receive, &events);
    protocol.handle_byte(0, receive, &events);
    assert(events.size() == 1);
    assert(events.front().absolute && events.front().x == 32768 && events.front().y == 16384);
    assert(events.front().wheel == -1 && events.front().buttons == 1);

    fake.queue.push_back(0x20);
    fake.queue.push_back(1);
    fake.queue.push_back(2);
    fake.queue.push_back(0);
    protocol.handle_byte(0x08, receive, &events);
    protocol.handle_byte(0, receive, &events);
    protocol.handle_byte(0, receive, &events);
    assert(events.size() == 2 && events.back().x == 1 && events.back().y == 2);

    Fake malformed;
    ps2::VMwareMouseProtocol broken;
    assert(broken.initialize(true, call, &malformed));
    malformed.queue.push_back(1);
    malformed.queue.push_back(2);
    malformed.queue.push_back(3);
    broken.handle_byte(0x08, receive, &events);
    broken.handle_byte(0, receive, &events);
    broken.handle_byte(0, receive, &events);
    assert(!broken.active() && broken.faulted() && malformed.disabled);
    std::puts("VMware absolute pointer protocol: handshake, queue decode, wheel, malformed queue recovery PASS");
}
'''


class VMwareMouseProtocolTests(unittest.TestCase):
    def test_protocol(self):
        with tempfile.TemporaryDirectory(prefix="xj380-vmmouse-") as directory:
            work = Path(directory)
            source = work / "harness.cpp"
            source.write_text(HARNESS)
            executable = work / "vmmouse"
            subprocess.run([
                os.environ.get("CXX", "g++"), "-std=c++17", "-O2", "-g", "-fsanitize=address,undefined",
                "-fno-omit-frame-pointer", "-I" + str(ROOT), "-idirafter", str(ROOT / "include"),
                str(ROOT / "driver/ps2/vmmouse.cpp"), str(source), "-o", str(executable),
            ], check=True, timeout=60)
            subprocess.run([str(executable)], check=True, timeout=20, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
