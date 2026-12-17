// Independent RCS ring consumer for command publication and PIPE_CONTROL
// retirement. Native instruction arithmetic is validated by the EU-byte test.
#include "../kmod/gpu/intel/intel_render_ring.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

namespace {
constexpr uint32_t kTail = 0x2030, kHead = 0x2034, kStart = 0x2038, kControl = 0x203c, kMode = 0x209c;

struct Device
{
    gpu::IntelGttAllocation              ring{}, status{};
    std::map<uint32_t, uint32_t>         registers;
    std::vector<std::array<uint32_t, 2>> writes;
    uint64_t                             clock{}, last_value{};
    uint32_t                             walkers{}, fences{}, wraps{};
    bool                                 refuse_tail{}, refuse_idle{};

    Device()
    {
        for (auto *allocation : {&ring, &status})
        {
            allocation->address = allocation == &ring ? 0x8000000 : 0x8002000;
            allocation->pages   = 1;
            allocation->memory  = {allocation->address + 0x20000000, 4096, std::aligned_alloc(4096, 4096)};
            assert(allocation->memory.data);
            std::memset(allocation->memory.data, 0, 4096);
        }
        registers[kMode] = 1U << 9;
    }

    ~Device()
    {
        // Synthetic device reset removes all references before host storage is freed.
        registers.clear();
        std::free(ring.memory.data);
        std::free(status.memory.data);
    }

    gpu::IntelRegisterIo io()
    {
        return {this, [](void *p, uint32_t offset) { return static_cast<Device *>(p)->registers[offset]; },
                [](void *p, uint32_t offset, uint32_t value) {
                    auto &d = *static_cast<Device *>(p);
                    d.writes.push_back({offset, value});
                    if (offset == kMode)
                    {
                        assert((value >> 16) == (1U << 8)); // No BCS-only bypass-fence writes on RCS.
                        const uint32_t mask = value >> 16;
                        d.registers[offset] = (d.registers[offset] & ~mask) | (value & mask);
                        if ((value & (1U << 8)) && !d.refuse_idle) d.registers[offset] |= 1U << 9;
                    }
                    else
                    {
                        if (offset == kTail && (d.registers[kControl] & 1) && d.refuse_tail) return;
                        if (offset == kHead || offset == kStart) assert(!(d.registers[kControl] & 1));
                        d.registers[offset] = value;
                        if (offset == kTail && (d.registers[kControl] & 1)) d.registers[kMode] &= ~(1U << 9);
                    }
                },
                [](void *p) { return static_cast<Device *>(p)->clock; },
                [](void *p, uint64_t ns) { static_cast<Device *>(p)->clock += ns; }};
    }

    void drain(bool store = true)
    {
        auto          *words    = static_cast<const uint32_t *>(ring.memory.data);
        uint32_t       position = registers[kHead] & 0x1ffffc;
        const uint32_t tail     = registers[kTail];
        while (position != tail)
        {
            assert(position < 4096);
            const uint32_t header = words[position / 4];
            uint32_t       length = !header || header == 0x69040002 ? 1 : (header & 255) + 2;
            assert(position + length * 4 <= 4096);
            if ((header & 0xffff0000) == 0x71050000)
            {
                assert(length == 11);
                ++walkers;
            }
            if ((header & 0xffff0000) == 0x7a000000 && (words[position / 4 + 1] & (1U << 14)))
            {
                const uint32_t flags = words[position / 4 + 1];
                assert(length == 5 && (flags & ((1U << 24) | (1U << 20) | (1U << 18) | (1U << 5))) ==
                                          ((1U << 24) | (1U << 20) | (1U << 18) | (1U << 5)));
                assert(words[position / 4 + 2] == status.address);
                last_value = words[position / 4 + 3] | (uint64_t(words[position / 4 + 4]) << 32);
                if (store) *static_cast<uint64_t *>(status.memory.data) = last_value;
                ++fences;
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

void compute_frames()
{
    Device                 d;
    gpu::HaswellRenderRing ring;
    d.registers[0x229c] = 1U << 9;
    assert(ring.start(d.io(), d.ring, d.status) == G2D_BUSY && d.writes.empty());
    d.registers[0x229c] = 0;
    assert(ring.start(d.io(), d.ring, d.status) == G2D_OK);
    alignas(64) uint32_t           page[1024]{};
    uint32_t                       words[96]{}, count{};
    const gpu::IntelComputeStorage heap{0x9000000, 4096, page};
    const gpu::IntelPixelDispatch  dispatch{
        G2D_OP_COMPOSITE,
        G2D_BLEND_LEGACY_SHEET,
         {0xb000000, 8192, 37, 19, 192, G2D_RGBA8888},
         {0xa000000, 4096, 23, 17, 128, G2D_BGRA8888},
         {2, 3, 19, 11},
        7,
        5,
        0
    };
    assert(gpu::intel_haswell_compute(heap, dispatch, words, 96, &count, 140) == G2D_OK);
    for (uint64_t frame = 1; frame <= 512; ++frame)
    {
        const G2DDriverFence ticket{71, frame};
        const auto           before = d.writes.size();
        assert(ring.submit(words, count, ticket) == G2D_OK);
        assert(d.writes.size() == before + 1 && d.writes.back()[0] == kTail);
        assert(!(d.registers[kTail] & 7));
        assert(ring.poll(ticket) == G2D_PENDING);
        assert(ring.submit(words, count, {71, frame + 1}) == G2D_BUSY);
        assert(ring.poll({72, frame}) == G2D_INVALID);
        d.drain();
        assert(ring.poll(ticket) == G2D_OK && ring.poll(ticket) == G2D_OK);
    }
    assert(d.walkers == 512 && d.fences == 512 && d.wraps > 10);
    assert(ring.submit(nullptr, 0, {71, 513}) == G2D_OK);
    d.drain(false);
    assert(ring.poll({71, 513}) == G2D_PENDING); // Idle RCS is insufficient without the ordered QWord store.
    *static_cast<uint64_t *>(d.status.memory.data) = d.last_value;
    assert(ring.poll({71, 513}) == G2D_OK);
    assert(ring.stop() == G2D_OK && ring.stop() == G2D_OK && !(d.registers[kControl] & 1));
}

void faults()
{
    for (uint32_t fault = 0; fault < 5; ++fault)
    {
        Device                 d;
        gpu::HaswellRenderRing ring;
        assert(ring.start(d.io(), d.ring, d.status) == G2D_OK);
        d.refuse_tail = fault == 0;
        const G2DDriverFence ticket{73, 1};
        assert(ring.submit(nullptr, 0, ticket) == (fault ? G2D_OK : G2D_PENDING));
        if (fault == 1) d.clock += G2D_DEVICE_TIMEOUT_NS;
        if (fault == 2) d.registers[kStart] += 4096;
        if (fault == 3) d.registers[0x229c] |= 1U << 9;
        if (fault == 4) *static_cast<uint64_t *>(d.status.memory.data) = 99;
        assert(ring.poll(ticket) == (fault == 1 ? G2D_TIMED_OUT : G2D_DEVICE_LOST));
        assert(ring.stop() == G2D_DEVICE_LOST && (d.registers[kControl] & 1));
    }
}
} // namespace

int main()
{
    compute_frames();
    faults();
    std::puts("Haswell RCS transport: 512 native compute streams, ordered cache/QWord fence, wrap, stop and quarantine "
              "passed");
}
