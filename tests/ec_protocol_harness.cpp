// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/driver/acpi/ec_protocol.h"

#include <cassert>
#include <vector>

struct Model
{
    uint64_t              now   = 0;
    unsigned              polls = 0, stalls = 0;
    bool                  frozen = false, backwards = false, stuck_ibf = false, stuck_obf = false;
    uint8_t               command = 0, address = 0, phase = 0, busy = 0, output = 0;
    uint8_t               memory[256]{};
    std::vector<unsigned> writes;
};

static AcpiEcTransport transport(Model *model)
{
    return {model,
            [](void *p) -> uint8_t {
                auto &m = *(Model *)p;
                ++m.polls;
                if (m.stuck_ibf) return 2;
                if (m.busy)
                {
                    --m.busy;
                    return 2;
                }
                return m.output && !m.stuck_obf ? 1 : 0;
            },
            [](void *p) -> uint8_t {
                auto &m = *(Model *)p;
                assert(m.output);
                m.output = 0;
                return m.command == 0x84 ? 0x42 : m.memory[m.address];
            },
            [](void *p, uint8_t command) {
                auto &m = *(Model *)p;
                assert(!m.busy && (command == 0x80 || command == 0x81 || command == 0x84));
                m.command = command;
                m.phase   = 0;
                m.busy    = 2;
                if (command == 0x84) m.output = 1;
                m.writes.push_back(0x100 | command);
            },
            [](void *p, uint8_t data) {
                auto &m = *(Model *)p;
                assert(!m.busy);
                m.writes.push_back(data);
                if (!m.phase++)
                {
                    m.address = data;
                    if (m.command == 0x80) m.output = 1;
                }
                else
                {
                    assert(m.command == 0x81);
                    m.memory[m.address] = data;
                }
                m.busy = 2;
            },
            [](void *p) { return ((Model *)p)->now; },
            [](void *p) {
                auto &m = *(Model *)p;
                ++m.stalls;
                if (m.backwards)
                    --m.now;
                else if (!m.frozen)
                    m.now += 10000;
            }};
}

int main()
{
    Model normal;
    normal.memory[0xA0] = 0x5A;
    auto    io          = transport(&normal);
    uint8_t value       = 0;
    assert(acpi_ec_read_byte(io, 0xA0, &value) && value == 0x5A);
    assert((normal.writes == std::vector<unsigned>{0x180, 0xA0}));
    assert(acpi_ec_write_byte(io, 0xFF, 0xA5) && normal.memory[0xFF] == 0xA5);
    assert((normal.writes == std::vector<unsigned>{0x180, 0xA0, 0x181, 0xFF, 0xA5}));
    assert(normal.stalls > 0); // Every IBF delay was honored.
    assert(acpi_ec_query(io, &value) && value == 0x42);
    assert(normal.writes.back() == 0x184);

    Model input;
    input.stuck_ibf = true;
    assert(!acpi_ec_read_byte(transport(&input), 0, &value));
    assert(input.writes.empty() && input.now == 500000000);
    Model output;
    output.stuck_obf = true;
    assert(!acpi_ec_read_byte(transport(&output), 0, &value));
    assert(output.now >= 500000000 && output.writes.size() == 2);
    Model stopped;
    stopped.stuck_ibf = stopped.frozen = true;
    assert(!acpi_ec_write_byte(transport(&stopped), 0, 0));
    assert(stopped.polls == 500000 && stopped.writes.empty());
    Model backwards;
    backwards.stuck_ibf = backwards.backwards = true;
    backwards.now                             = 100;
    assert(!acpi_ec_read_byte(transport(&backwards), 0, &value));
    assert(backwards.polls == 2 && backwards.writes.empty());
}
