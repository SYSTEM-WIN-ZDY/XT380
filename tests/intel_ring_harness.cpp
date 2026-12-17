// Check real BCS register programming and independently consume the published
// ring. This validates transport ordering; it is not physical GPU acceptance.
#include "../kmod/gpu/intel/intel_ring.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

namespace {
constexpr uint32_t kTail = 0x22030, kHead = 0x22034, kStart = 0x22038, kControl = 0x2203c, kMode = 0x2209c;

G2DDriverFence ticket(uint64_t sequence)
{
    return {17, sequence};
}

struct Device
{
    std::map<uint32_t, uint32_t>         registers;
    std::vector<std::array<uint32_t, 2>> writes;
    gpu::IntelGttAllocation              ring{}, status{};
    uint64_t                             clock{}, last_sequence{};
    uint32_t                             draws{}, fences{}, wraps{};
    bool                                 refuse_idle{}, refuse_enable{}, refuse_tail{}, run_on_sleep{};

    Device()
    {
        ring.address   = 0x100000;
        status.address = 0x102000;
        ring.pages = status.pages = 1;
        for (auto *memory : {&ring, &status})
        {
            memory->memory = {0x400000 + memory->address, 4096, std::aligned_alloc(4096, 4096)};
            assert(memory->memory.data);
            std::memset(memory->memory.data, 0xa5, 4096);
        }
        registers[kMode] = 1U << 9;
    }

    ~Device()
    {
        // The harness is the independent device owner. Its synthetic reset
        // removes all references before freeing test allocations, even on faults.
        registers.clear();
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
            if ((value & (1U << 8)) && !device.refuse_idle) device.registers[offset] |= 1U << 9;
        }
        else
        {
            if (offset == kTail && (device.registers[kControl] & 1) && device.refuse_tail) return;
            if (offset == kHead || offset == kStart) assert(!(device.registers[kControl] & 1));
            if (offset == kControl && (value & 1))
            {
                assert((device.registers[kMode] & (1U << 8)) && device.registers[kHead] == device.registers[kTail]);
                if (device.refuse_enable) return;
            }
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
        auto &device  = *static_cast<Device *>(context);
        device.clock += ns;
        if (device.run_on_sleep) device.drain();
    }

    gpu::IntelRegisterIo io()
    {
        return {this, read, write, now, sleep};
    }

    void drain(bool store_fence = true)
    {
        uint32_t       position = registers[kHead] & 0x1ffffc;
        const uint32_t tail     = registers[kTail];
        const auto    *words    = static_cast<const uint32_t *>(ring.memory.data);
        for (uint32_t budget = 0; position != tail; ++budget)
        {
            assert(budget < 1024 && position < 4096);
            const uint32_t word   = words[position / 4];
            uint32_t       length = 1;
            if (word == 0) {}
            else if (((word >> 23) & 0x3f) == 0x26)
            {
                length = (word & 0x3f) + 2;
                assert(length == 4 && position + 16 <= 4096);
                assert((word & ((1U << 14) | (1U << 18))) == ((1U << 14) | (1U << 18)));
                assert(words[position / 4 + 1] == (status.address | 4));
                last_sequence = words[position / 4 + 2] | (uint64_t(words[position / 4 + 3]) << 32);
                if (store_fence) *static_cast<uint64_t *>(status.memory.data) = last_sequence;
                ++fences;
            }
            else
            {
                assert((word >> 29) == 2 && ((word >> 22) & 0x7f) == 0x50);
                length = (word & 0xff) + 2;
                assert(length == 6 && position + length * 4 <= 4096);
                ++draws;
            }
            position += length * 4;
            if (position == 4096)
            {
                position = 0;
                ++wraps;
            }
        }
        registers[kHead]  = position;
        registers[kMode] |= 1U << 9;
    }
};

void frames_and_wrap()
{
    Device              device;
    gpu::HaswellBltRing ring;
    auto                overlap = device.status;
    overlap.address             = device.ring.address;
    assert(ring.start(device.io(), device.ring, overlap) == G2D_INVALID && device.writes.empty());
    device.registers[kControl] = 1;
    assert(ring.start(device.io(), device.ring, device.status) == G2D_BUSY && device.writes.empty());
    device.registers[kControl] = 0;
    device.registers[0x2229c]  = 1U << 9;
    assert(ring.start(device.io(), device.ring, device.status) == G2D_BUSY && device.writes.empty());
    device.registers[0x2229c] = 0;
    assert(ring.start(device.io(), device.ring, device.status) == G2D_OK && ring.healthy());
    assert(device.registers[kStart] == device.ring.address && device.registers[kControl] == 1);
    assert(ring.start(device.io(), device.ring, device.status) == G2D_BUSY);
    std::array<uint32_t, 512>     words{};
    uint32_t                      expected_draws = 0;
    const gpu::IntelLinearSurface surface{0x200000, 64 * 32 * 4, 64, 32, 64 * 4, G2D_RGBA8888};
    for (uint32_t frame = 1; frame <= 512; ++frame)
    {
        gpu::IntelBltEncoder encoder(gpu::IntelGeneration::Haswell, words.data(), words.size());
        const uint32_t       draws = frame % 15 + 1;
        for (uint32_t i = 0; i < draws; ++i)
            assert(encoder.fill(surface, {1, 2, 5, 7}, {uint8_t(frame), 2, 3, 127}) == G2D_OK);
        assert(encoder.finish(false) == G2D_OK);
        const auto before = device.writes.size();
        assert(ring.submit(words.data(), encoder.count() + 1, ticket(frame)) == G2D_INVALID);
        assert(ring.submit(words.data(), 512, ticket(frame)) == G2D_INVALID);
        assert(ring.submit(static_cast<uint32_t *>(device.ring.memory.data), 2, ticket(frame)) == G2D_INVALID);
        assert(device.writes.size() == before);
        assert(ring.submit(words.data(), encoder.count(), ticket(frame)) == G2D_OK);
        assert(device.writes.size() == before + 1 && device.writes.back()[0] == kTail);
        assert(ring.poll(ticket(frame + 1)) == G2D_INVALID && ring.poll(ticket(frame)) == G2D_PENDING);
        assert(ring.poll({18, frame}) == G2D_INVALID);
        assert(ring.submit(words.data(), encoder.count(), ticket(frame + 1)) == G2D_BUSY);
        device.drain();
        assert(ring.poll(ticket(frame)) == G2D_OK && ring.poll(ticket(frame)) == G2D_OK);
        expected_draws += draws;
    }
    assert(device.draws == expected_draws && device.fences == 512 && device.wraps > 4);
    // A matching parser head is insufficient without the GPU's ordered write.
    assert(ring.submit(nullptr, 0, ticket(513)) == G2D_OK);
    device.drain(false);
    assert(ring.poll(ticket(513)) == G2D_PENDING);
    *static_cast<uint64_t *>(device.status.memory.data) = device.last_sequence;
    assert(ring.poll(ticket(513)) == G2D_OK);
    assert(ring.submit(nullptr, 0, ticket(514)) == G2D_OK);
    device.run_on_sleep = true;
    assert(ring.stop() == G2D_OK && !ring.healthy() && device.registers[kControl] == 0);
    assert(ring.stop() == G2D_OK);
}

void faults_remain_owned()
{
    for (uint32_t fault = 0; fault < 4; ++fault)
    {
        Device              device;
        gpu::HaswellBltRing ring;
        assert(ring.start(device.io(), device.ring, device.status) == G2D_OK);
        assert(ring.submit(nullptr, 0, ticket(1)) == G2D_OK);
        if (fault == 0) device.clock += G2D_DEVICE_TIMEOUT_NS;
        if (fault == 1) device.registers[kHead] = 4096;
        if (fault == 2) device.registers[kStart] += 4096;
        if (fault == 3) *static_cast<uint64_t *>(device.status.memory.data) = 100;
        assert(ring.poll(ticket(1)) == (fault == 0 ? G2D_TIMED_OUT : G2D_DEVICE_LOST));
        assert(!ring.healthy() && ring.stop() == G2D_DEVICE_LOST);
        assert(ring.start(device.io(), device.ring, device.status) == G2D_BUSY);
        assert(device.registers[kControl] & 1); // Never report DMA retirement after a timeout.
    }
    Device              device;
    gpu::HaswellBltRing ring;
    device.refuse_idle      = true;
    device.registers[kMode] = 0;
    assert(ring.start(device.io(), device.ring, device.status) == G2D_TIMED_OUT);
    assert(ring.stop() == G2D_DEVICE_LOST);

    Device              ambiguous;
    gpu::HaswellBltRing posted;
    assert(posted.start(ambiguous.io(), ambiguous.ring, ambiguous.status) == G2D_OK);
    ambiguous.refuse_tail = true;
    assert(posted.submit(nullptr, 0, ticket(1)) == G2D_PENDING);
    assert(posted.poll(ticket(1)) == G2D_DEVICE_LOST && posted.stop() == G2D_DEVICE_LOST);
    assert(ambiguous.registers[kControl] & 1); // Ambiguous publication is accepted, never replayable rejection.
}
} // namespace

int main()
{
    frames_and_wrap();
    faults_remain_owned();
    std::puts("Haswell BCS ring: ordered publication, wrap, GPU QWord fences, stop and fault quarantine passed");
}
