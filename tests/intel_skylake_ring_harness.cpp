// Independent Gen9 BCS ring consumer. This verifies command publication and
// retirement rules; it does not substitute for execution on Skylake silicon.
#include "../kmod/gpu/intel/intel_skylake_ring.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

namespace {
constexpr uint32_t kTail = 0x22030, kHead = 0x22034, kStart = 0x22038, kControl = 0x2203c;
constexpr uint32_t kMode = 0x2209c, kGfxMode = 0x2229c;

G2DDriverFence ticket(uint64_t sequence)
{
    return {29, sequence};
}

struct Device
{
    std::map<uint32_t, uint32_t>         registers;
    std::vector<std::array<uint32_t, 2>> writes;
    gpu::IntelGttAllocation              ring{}, status{};
    uint64_t                             clock{}, last_sequence{};
    uint32_t                             fills{}, copies{}, barriers{}, fences{}, wraps{};
    bool                                 refuse_tail{};

    Device()
    {
        for (auto *memory : {&ring, &status})
        {
            memory->address = memory == &ring ? 0x120000 : 0x122000;
            memory->pages   = 1;
            memory->memory  = {0x800000 + memory->address, 4096, std::aligned_alloc(4096, 4096)};
            assert(memory->memory.data);
            std::memset(memory->memory.data, 0xa5, 4096);
        }
        registers[kMode] = 1U << 9;
    }

    ~Device()
    {
        registers.clear(); // The independent test owner drops every synthetic DMA reference.
        std::free(ring.memory.data);
        std::free(status.memory.data);
    }

    static uint32_t read(void *context, uint32_t offset)
    {
        return static_cast<Device *>(context)->registers[offset];
    }

    static void write(void *context, uint32_t offset, uint32_t value)
    {
        auto &device = *static_cast<Device *>(context);
        device.writes.push_back({offset, value});
        if (offset == kMode)
        {
            const uint32_t mask      = value >> 16;
            device.registers[offset] = (device.registers[offset] & ~mask) | (value & mask);
            if ((value & (1U << 8)) != 0) device.registers[offset] |= 1U << 9;
        }
        else
        {
            if (offset == kTail && (device.registers[kControl] & 1) && device.refuse_tail) return;
            if (offset == kHead || offset == kStart) assert(!(device.registers[kControl] & 1));
            device.registers[offset] = value;
            if (offset == kTail && (device.registers[kControl] & 1)) device.registers[kMode] &= ~(1U << 9);
        }
    }

    static uint64_t now(void *context)
    {
        return static_cast<Device *>(context)->clock;
    }

    static void sleep(void *context, uint64_t ns)
    {
        static_cast<Device *>(context)->clock += ns;
    }

    gpu::IntelRegisterIo io()
    {
        return {this, read, write, now, sleep};
    }

    void drain()
    {
        auto          *words    = static_cast<const uint32_t *>(ring.memory.data);
        uint32_t       position = registers[kHead] & 0x1ffffc;
        const uint32_t tail     = registers[kTail];
        for (uint32_t budget = 0; position != tail; ++budget)
        {
            assert(budget < 2048 && position < 4096);
            const uint32_t header = words[position / 4];
            uint32_t       length = 1;
            if (!header) {}
            else if ((header >> 29) == 2 && ((header >> 22) & 0x7f) == 0x50)
            {
                length = (header & 0xff) + 2;
                assert(length == 7 && position + length * 4 <= 4096);
                ++fills;
            }
            else if ((header >> 29) == 2 && ((header >> 22) & 0x7f) == 0x53)
            {
                length = (header & 0xff) + 2;
                assert(length == 10 && position + length * 4 <= 4096);
                ++copies;
            }
            else
            {
                assert(((header >> 23) & 0x3f) == 0x26);
                length = (header & 0x3f) + 2;
                assert(length == 5 && position + length * 4 <= 4096);
                if (header & (1U << 14))
                {
                    assert(header & (1U << 18));
                    assert(words[position / 4 + 1] == (status.address | 4));
                    assert(words[position / 4 + 2] == 0);
                    last_sequence = words[position / 4 + 3] | (uint64_t(words[position / 4 + 4]) << 32);
                    *static_cast<uint64_t *>(status.memory.data) = last_sequence;
                    ++fences;
                }
                else
                {
                    assert(!(header & ((1U << 14) | (1U << 18))));
                    ++barriers;
                }
            }
            position += length * 4;
            if (position == 4096)
            {
                position = 0;
                ++wraps;
            }
        }
        registers[kHead]  = tail;
        registers[kMode] |= 1U << 9;
    }
};

void generations_and_fences()
{
    Device              device;
    gpu::SkylakeBltRing ring;
    device.registers[kGfxMode] = 1U << 15; // Execlists are boot-owned; direct ring must refuse.
    assert(ring.start(device.io(), device.ring, device.status) == G2D_BUSY && device.writes.empty());
    device.registers[kGfxMode] = 1U << 9; // PPGTT is unsupported by this GGTT-only owner.
    assert(ring.start(device.io(), device.ring, device.status) == G2D_BUSY && device.writes.empty());
    device.registers[kGfxMode] = 0;
    assert(ring.start(device.io(), device.ring, device.status) == G2D_OK);
    const gpu::IntelLinearSurface surface{0x200000, 64 * 32 * 4, 64, 32, 64 * 4, G2D_RGBA8888};
    std::array<uint32_t, 32>      words{};
    for (uint32_t frame = 1; frame <= 512; ++frame)
    {
        gpu::IntelBltEncoder encoder(gpu::IntelGeneration::Skylake, words.data(), words.size());
        assert(encoder.fill(surface, {1, 2, 5, 7}, {uint8_t(frame), 2, 3, 127}) == G2D_OK);
        assert(encoder.finish(false) == G2D_OK && !(encoder.count() & 1));
        const size_t before = device.writes.size();
        assert(ring.submit(words.data(), encoder.count(), ticket(frame)) == G2D_OK);
        assert(device.writes.size() == before + 1 && device.writes.back()[0] == kTail);
        assert((device.registers[kTail] & 7) == 0);
        assert(ring.poll(ticket(frame)) == G2D_PENDING);
        device.drain();
        assert(ring.poll(ticket(frame)) == G2D_OK);
    }
    assert(device.fills == 512 && device.fences == 512 && device.wraps > 4);
    assert(ring.stop() == G2D_OK && !(device.registers[kControl] & 1));
}

void ambiguous_tail_remains_owned()
{
    Device              device;
    gpu::SkylakeBltRing ring;
    assert(ring.start(device.io(), device.ring, device.status) == G2D_OK);
    device.refuse_tail = true;
    assert(ring.submit(nullptr, 0, ticket(1)) == G2D_PENDING);
    assert(ring.poll(ticket(1)) == G2D_DEVICE_LOST);
    assert(ring.stop() == G2D_DEVICE_LOST && (device.registers[kControl] & 1));
}
} // namespace

int main()
{
    generations_and_fences();
    ambiguous_tail_remains_owned();
    std::puts("Skylake Gen9 BCS ring: mode admission, QWord publication, fences, wrap and fault quarantine passed");
}
