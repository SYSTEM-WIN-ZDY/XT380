"""Run the production boot owner against delayed/interleaved device replies."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <ps2/boot_query.h>
#include <cassert>
#include <deque>
#include <vector>
#include <cstdio>
struct Device
{
    struct Byte { bool aux; uint8_t value; };
    std::deque<Byte> output;
    std::vector<uint8_t> writes, keys;
    uint64_t time = 1;
    uint8_t parameter = 0, rate = 100, resolution = 2, query = 0;
    unsigned slices = 0, commands = 0, resend = 0;
    bool prefix = false, inhibited = false, reporting = false, synaptics = false;
    bool absent = false, stuck = false, frozen = false, backwards = false, bad_bat = false;
    bool bad_status = false, resend_once = false, all_resend = false, lost_query_reply = false;
    bool lost_config_reply = false;
    unsigned reads = 0, data_reads = 0;

    void reply(uint8_t value) { output.push_back({true, value}); }
    static uint64_t clock(void *ctx)
    {
        auto &d = *static_cast<Device *>(ctx);
        if (d.backwards && d.time > 20000) return 0;
        return d.frozen ? 1 : (d.time += 1000);
    }
    static void pause(void *ctx) { static_cast<Device *>(ctx)->time += 1000000; }
    static bool key(void *ctx, uint8_t value)
    {
        auto &d = *static_cast<Device *>(ctx);
        if (d.keys.size() == 256) return false;
        d.keys.push_back(value);
        return true;
    }
    static uint8_t read(void *ctx, uint16_t port)
    {
        auto &d = *static_cast<Device *>(ctx);
        ++d.reads;
        if (port == 0x64)
            return (d.stuck ? 2 : 0) | (d.output.empty() ? 0 : 1 | (d.output.front().aux ? 0x20 : 0));
        assert(port == 0x60 && !d.output.empty());
        ++d.data_reads;
        auto b = d.output.front(); d.output.pop_front();
        return b.value;
    }
    static void write(void *ctx, uint16_t port, uint8_t value)
    {
        auto &d = *static_cast<Device *>(ctx);
        if (port == 0x64)
        {
            if (value == 0xd4) { assert(!d.prefix); d.prefix = true; }
            else if (value == 0xad) d.inhibited = true;
            else if (value == 0xae) d.inhibited = false;
            else assert(value == 0xa8 || value == 0x60);
            return;
        }
        assert(port == 0x60);
        if (!d.prefix) { assert(value == 0x47); return; }
        d.prefix = false;
        assert(d.inhibited);
        ++d.commands; d.writes.push_back(value);
        if (d.absent) return;
        if (d.all_resend || (d.resend_once && !d.resend++)) { d.reply(0xfe); return; }
        d.reply(0xfa);
        if (d.parameter)
        {
            if (d.parameter == 0xf3) d.rate = value;
            else { d.resolution = value; d.query = uint8_t((d.query << 2) | value); ++d.slices; }
            d.parameter = 0;
            return;
        }
        if (value == 0xff)
        {
            d.reporting = false; d.parameter = d.slices = d.query = 0;
            d.reply(d.bad_bat ? 0xfc : 0xaa); d.reply(0);
        }
        else if (value == 0xf5 || value == 0xf6)
        { d.reporting = false; d.slices = d.query = 0; }
        else if (value == 0xe8 || value == 0xf3) d.parameter = value;
        else if (value == 0xf2) d.reply(0);
        else if (value == 0xe9)
        {
            assert(!d.reporting); // Diagnostic queries may never run amid motion.
            if (d.slices == 4 && d.synaptics)
            {
                if (d.lost_query_reply) { d.lost_query_reply = false; return; }
                d.reply(d.query == 1 ? 0x80 : 1); d.reply(0x47); d.reply(d.query);
            }
            else
            {
                if (d.lost_config_reply && d.rate == 200)
                { d.lost_config_reply = false; return; }
                if (d.bad_status) { d.reply(0xff); return; }
                d.reply(0); d.reply(d.resolution); d.reply(d.rate);
            }
            d.slices = d.query = 0;
        }
        else if (value == 0xf4)
        {
            d.reporting = true;
            // A real device can immediately queue motion after its enable ACK.
            d.reply(8); d.reply(1); d.reply(0);
        }
        else assert(value == 0xe6);
    }
    ps2::BootIdentity run()
    { return ps2::BootQuery({this, read, write, clock, pause, key}).run(); }
};

int main()
{
    for (bool synaptics : {false, true})
    {
        Device d; d.synaptics = synaptics;
        d.output = {{false, 0xe0}, {false, 0x1d}, {true, 0x08}, {false, 0x9d}};
        const auto r = d.run();
        assert(!r.error && r.enabled && r.synaptics == synaptics);
        assert(r.before_valid && r.identify_valid && r.configured_valid);
        assert(r.modes_valid == synaptics && r.capabilities_valid == synaptics);
        assert(d.rate == 200 && d.resolution == 3 && d.reporting && !d.inhibited);
        assert(d.writes.back() == 0xf4 && d.output.size() == 3); // First motion is preserved.
        assert(d.keys == std::vector<uint8_t>({0xe0, 0x1d, 0x9d}));
        // Querying identity after F4, as the old sequence did, would first
        // consume movement (08), rather than the F2 ACK and ID queued behind it.
        Device::write(&d, 0x64, 0xad); Device::write(&d, 0x64, 0xd4);
        Device::write(&d, 0x60, 0xf2);
        assert(Device::read(&d, 0x60) == 8);
    }
    {
        Device d; d.synaptics = true; d.lost_query_reply = true;
        const auto r = d.run();
        assert(!r.error && r.query_error && r.recovered && r.enabled && !d.inhibited);
        assert(d.rate == 200 && d.resolution == 3 && d.output.size() == 3);
    }
    {
        Device d; d.lost_config_reply = true;
        const auto r = d.run();
        assert(!r.error && r.query_error && r.recovered && r.enabled && !d.inhibited);
        assert(!r.configured_valid && d.rate == 200 && d.resolution == 3);
    }
    {
        Device d; d.resend_once = true; const auto r = d.run();
        assert(r.enabled && !r.error && r.retries == 1);
    }
    {
        Device d; d.keys.resize(256); d.output = {{false, 0x1e}};
        const auto r = d.run();
        assert(!r.enabled && r.error && r.keys == 1 && r.keys_lost == 1);
        assert(!d.inhibited && d.commands == 0);
    }
    for (unsigned fault = 0; fault < 6; ++fault)
    {
        Device d; d.absent = fault == 0; d.stuck = fault == 1;
        d.bad_bat = fault == 2; d.all_resend = fault == 3;
        d.frozen = fault == 4; d.absent |= d.frozen;
        d.backwards = fault == 5;
        const auto r = d.run();
        if (fault < 5) assert(r.error && !r.enabled && !d.inhibited && d.commands <= 8);
        else assert(!d.inhibited && (!r.enabled || (d.rate == 200 && d.resolution == 3)));
        assert(d.reads < 1500000); // Finite even with broken time or IBF.
    }
    puts("PASS boot identity, reply ownership, keyboard retention, recovery and bounded failure");
}
'''

class BootQueryTests(unittest.TestCase):
    def test_boot_transactions_with_immediate_motion_and_failures(self):
        with tempfile.TemporaryDirectory(prefix='xj380-ps2-boot-') as temporary:
            work = Path(temporary)
            (work / 'test.cpp').write_text(HARNESS)
            subprocess.run(['g++', '-std=c++17', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
                            '-idirafter', str(ROOT / 'include'), str(work / 'test.cpp'), '-o', str(work / 'test')],
                           check=True, timeout=60)
            subprocess.run([work / 'test'], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0', 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
