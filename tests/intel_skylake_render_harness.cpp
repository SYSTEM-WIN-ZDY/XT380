// Independent logical-context/ELSP/CSB consumer. CPU memory stands in for pinned
// GGTT pages; no production submission code is duplicated in this device model.
#include "../kmod/gpu/intel/intel_skylake_render.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

namespace {
constexpr uint32_t kGfx = 0x229c, kElsp = 0x2230, kStatus = 0x2234, kCsb = 0x2370, kPointer = 0x23a0;

struct Device
{
    gpu::IntelGttAllocation              ring{}, context{}, status{};
    std::map<uint32_t, uint32_t>         registers;
    std::vector<std::array<uint32_t, 2>> writes;
    uint32_t descriptor[4]{}, descriptor_count{}, submissions{}, resets{}, walkers{}, fences{};
    uint64_t clock{}, last_value{};
    bool     refuse_ready{}, refuse_reset{}, lose_mode_on_submit{};

    Device()
    {
        uint32_t address = 0x08000000;
        for (auto *allocation : {&ring, &context, &status})
        {
            allocation->pages    = allocation == &ring ? 64 : allocation == &context ? 20 : 1;
            allocation->address  = address;
            const uint32_t bytes = allocation->pages * 4096;
            allocation->memory   = {address + 0x20000000, bytes, std::aligned_alloc(4096, bytes)};
            assert(allocation->memory.data);
            std::memset(allocation->memory.data, 0, bytes);
            address += bytes + 4096;
        }
        registers[kStatus]  = 1;
        registers[kPointer] = 7;
        registers[0xb118]   = 0x40400000;
        registers[0xb020]   = 0x10;
    }

    ~Device()
    {
        // The synthetic device is destroyed/reset before quarantined host pages.
        registers.clear();
        for (auto *allocation : {&ring, &context, &status})
            std::free(allocation->memory.data);
    }

    void event(uint32_t flags, uint32_t id)
    {
        uint32_t index                  = registers[kPointer] & 7;
        index                           = index == 7 ? 0 : (index + 1) % 6;
        registers[kCsb + index * 8]     = flags;
        registers[kCsb + index * 8 + 4] = id;
        registers[kPointer]             = (registers[kPointer] & ~7U) | index;
    }

    void restore_context()
    {
        assert(descriptor[0] == 0 && descriptor[1] == 0 && descriptor[2] == 1);
        assert(descriptor[3] == (context.address | 0x0d)); // Valid, force restore, legacy32, no PPGTT.
        assert(registers[kGfx] == (1U << 15));
        assert(!(registers[kStatus] & 0xc01c)); // Never submit into a current/pending list.
        const auto *state = static_cast<const uint32_t *>(context.memory.data) + 1024;
        assert(state[0] == 0 && state[1] == 0x1100101b && state[3] == 0xffff0001);
        const uint32_t fields[]{0x2244, 0x2034, 0x2030, 0x2038, 0x203c, 0x2168, 0x2140,
                                0x2110, 0x211c, 0x2114, 0x2118, 0x21c0, 0x21c4, 0x21c8};
        for (uint32_t i = 0; i < 14; ++i)
        {
            assert(state[2 + i * 2] == fields[i]);
            registers[fields[i]] = state[3 + i * 2];
        }
        assert(state[5] == 0 && !(state[7] & 7) && state[7] > 0 && state[7] < ring.pages * 4096 - 64);
        assert(state[9] == ring.address && state[11] == ((ring.pages * 4096 - 4096) | 1));
        assert(state[0x21] == 0x11001011 && state[0x22] == 0x23a8 && state[0x23] == 0);
        const uint32_t pdps[]{0x228c, 0x2288, 0x2284, 0x2280, 0x227c, 0x2278, 0x2274, 0x2270};
        for (uint32_t i = 0; i < 8; ++i)
            assert(state[0x24 + i * 2] == pdps[i] && state[0x25 + i * 2] == 0);
        assert(state[0x41] == 0x11000001 && state[0x42] == 0x20c8 && state[0x43] == 0x80048088);
        assert(state[0x44] == 0x61040001 && state[0x45] == 0 && state[0x46] == 0);
        registers[kStatus] = (1U << 14) | 0x10;
        event(1, 0xdeadbeef); // PRM: other idle-to-active fields are undefined.
        ++submissions;
    }

    gpu::IntelRegisterIo io()
    {
        return {this, [](void *p, uint32_t offset) { return static_cast<Device *>(p)->registers[offset]; },
                [](void *p, uint32_t offset, uint32_t value) {
                    auto &d = *static_cast<Device *>(p);
                    d.writes.push_back({offset, value});
                    // No direct ring pointer/control or power-clock writes in logical-context scheduling.
                    assert(offset != 0x2030 && offset != 0x2034 && offset != 0x2038 && offset != 0x203c &&
                           offset != 0x20c8 && offset < 0x22000);
                    if (offset == 0x20d0)
                    {
                        assert(value == 0x00010001);
                        d.registers[offset] = d.refuse_ready ? 1 : 3;
                    }
                    else if (offset == 0x941c)
                    {
                        assert(value == 2 && d.registers[0x20d0] == 3 && !(d.registers[kStatus] & 0xc01c));
                        ++d.resets;
                        d.registers[offset] = d.refuse_reset ? 2 : 0;
                        if (!d.refuse_reset)
                        {
                            d.registers[0x20d0] = d.registers[0x203c] = d.registers[kGfx] = 0;
                            d.registers[kStatus]                                          = 1;
                            d.registers[kPointer]                                         = 7;
                        }
                    }
                    else if (offset == kGfx)
                    {
                        assert(d.resets && value == 0x80008000);
                        d.registers[offset] = value & 0xffff;
                    }
                    else if (offset == kPointer)
                    {
                        assert((value >> 24) == 7 && ((value >> 8) & 7) <= 5);
                        d.registers[offset] = (d.registers[offset] & 7) | (value & 0x700);
                    }
                    else if (offset == kElsp)
                    {
                        assert(d.descriptor_count < 4);
                        d.descriptor[d.descriptor_count++] = value;
                        if (d.descriptor_count == 4)
                        {
                            d.restore_context();
                            d.descriptor_count = 0;
                            if (d.lose_mode_on_submit) d.registers[kGfx] = 0;
                        }
                    }
                    else
                    {
                        assert(offset == 0x20a8 && value == 0xffffffffU);
                        d.registers[offset] = value;
                    }
                },
                [](void *p) { return static_cast<Device *>(p)->clock; },
                [](void *p, uint64_t ns) { static_cast<Device *>(p)->clock += ns; }};
    }

    void drain_work(bool store = true, bool retire = true)
    {
        const auto    *words = static_cast<const uint32_t *>(ring.memory.data);
        const uint32_t count = registers[0x2030] / 4;
        uint32_t       pos = 0, post_sync = 0;
        bool           pre_stall = false;
        while (pos < count)
        {
            const uint32_t header = words[pos];
            if (!header || (header & 0xffff0000) == 0x69040000)
            {
                ++pos;
                continue;
            }
            const uint32_t length = (header & 255) + 2;
            assert(pos + length <= count);
            if ((header & 0xff800000) == 0x11000000)
            {
                assert(pos && !words[pos - 1] && (length & 1));
                for (uint32_t i = 1; i < length; i += 2)
                    registers[words[pos + i]] = words[pos + i + 1];
            }
            if ((header & 0xffff0000) == 0x71050000)
            {
                assert(length == 15 && registers[0xc804] == 1 && registers[0xb020] == 0x00100010);
                assert(registers[0x7034] == 0x80000140 && (registers[0xb118] & (1U << 21)));
                ++walkers;
            }
            if ((header & 0xffff0000) == 0x7a000000)
            {
                assert(length == 6);
                const uint32_t flags = words[pos + 1];
                if (flags & (1U << 14))
                {
                    assert(pre_stall && (flags & (1U << 24)) && (flags & (1U << 18)) && (flags & (1U << 5)));
                    assert(words[pos + 2] == status.address && words[pos + 3] == 0);
                    last_value = words[pos + 4] | (uint64_t(words[pos + 5]) << 32);
                    if (store) *static_cast<uint64_t *>(status.memory.data) = last_value;
                    ++post_sync;
                    ++fences;
                }
                pre_stall = flags & (1U << 20);
            }
            pos += length;
        }
        assert(post_sync == 1);
        if (retire)
        {
            registers[kStatus] = 1;
            event(0x18, 1);
        }
    }
};

void frames_and_retirement()
{
    Device                  d;
    gpu::SkylakeRenderQueue queue;
    assert(queue.start(d.io(), d.ring, d.context, d.status) == G2D_OK && d.resets == 1);
    alignas(64) uint32_t           page[1024]{};
    uint32_t                       words[128]{}, count{};
    const gpu::IntelComputeStorage heap{0x09000000, 4096, page};
    const gpu::IntelPixelDispatch  dispatch{
        G2D_OP_COMPOSITE,
        G2D_BLEND_LEGACY_SHEET,
         {0x0b000000, 8192, 37, 19, 192, G2D_RGBA8888},
         {0x0a000000, 4096, 23, 17, 128, G2D_BGRA8888},
         {2, 3, 19, 11},
        7,
        5,
        0
    };
    assert(gpu::intel_skylake_compute(heap, dispatch, words, 128, &count) == G2D_OK);
    for (uint64_t frame = 1; frame <= 512; ++frame)
    {
        const G2DDriverFence ticket{81, frame};
        const auto           before = d.writes.size();
        assert(queue.submit(words, count, ticket) == G2D_PENDING);
        assert(d.submissions == frame && d.writes.size() == before + 4);
        assert(queue.poll(ticket) == G2D_PENDING);
        const std::vector<uint8_t> ring(static_cast<uint8_t *>(d.ring.memory.data),
                                        static_cast<uint8_t *>(d.ring.memory.data) + d.ring.memory.bytes);
        const std::vector<uint8_t> context(static_cast<uint8_t *>(d.context.memory.data),
                                           static_cast<uint8_t *>(d.context.memory.data) + d.context.memory.bytes);
        assert(queue.submit(words, count, {81, frame + 1}) == G2D_BUSY);
        assert(std::memcmp(ring.data(), d.ring.memory.data, ring.size()) == 0);
        assert(std::memcmp(context.data(), d.context.memory.data, context.size()) == 0);
        assert(queue.poll({82, frame}) == G2D_INVALID);
        d.drain_work(true, false);
        assert(queue.poll(ticket) == G2D_PENDING); // The QWord store does not retire a live logical context.
        d.registers[kStatus] = 1;
        assert(queue.poll(ticket) == G2D_PENDING); // Queue-idle plus QWord still needs the matching CSB.
        d.event(0x18, 1);
        assert(queue.poll(ticket) == G2D_OK && queue.poll(ticket) == G2D_OK);
    }
    assert(d.walkers == 512 && d.fences == 512);
    assert(queue.submit(nullptr, 0, {81, 513}) == G2D_PENDING);
    d.drain_work(false);
    assert(queue.poll({81, 513}) == G2D_PENDING); // Nor can context-complete replace the write fence.
    *static_cast<uint64_t *>(d.status.memory.data) = d.last_value;
    assert(queue.poll({81, 513}) == G2D_OK);
    assert(queue.stop() == G2D_OK && queue.stop() == G2D_OK && d.resets == 2);
}

void admission_and_rejection()
{
    for (uint32_t variant = 0; variant < 9; ++variant)
    {
        Device                  d;
        gpu::SkylakeRenderQueue queue;
        auto                    context = d.context;
        switch (variant)
        {
        case 0: d.registers[0x203c] = 1; break;
        case 1: d.registers[kGfx] = 1U << 9; break;
        case 2: d.registers[kStatus] = 4; break;
        case 3: d.registers[kStatus] = 1U << 14; break;
        case 4: d.registers[0x20d0] = 1; break;
        case 5: d.registers[0x941c] = 8; break;
        case 6: context.pages = 19; break;
        case 7: context.address = d.ring.address; break;
        case 8: context.memory.data = d.ring.memory.data; break;
        }
        assert(queue.start(d.io(), d.ring, context, d.status) == (variant < 6 ? G2D_BUSY : G2D_INVALID));
        assert(d.writes.empty() && queue.stop() == G2D_OK);
    }
    Device                  d;
    gpu::SkylakeRenderQueue queue;
    assert(queue.start(d.io(), d.ring, d.context, d.status) == G2D_OK);
    const auto before = d.writes.size();
    uint32_t   words[4]{};
    assert(queue.submit(words, 1, {81, 1}) == G2D_INVALID);
    assert(queue.submit(words, 2, {81, 0}) == G2D_INVALID);
    assert(queue.submit(nullptr, 2, {81, 1}) == G2D_INVALID);
    assert(queue.submit(static_cast<uint32_t *>(d.context.memory.data), 2, {81, 1}) == G2D_INVALID);
    assert(d.writes.size() == before && queue.stop() == G2D_OK);
}

void faults()
{
    for (uint32_t variant = 0; variant < 7; ++variant)
    {
        Device                  d;
        gpu::SkylakeRenderQueue queue;
        d.refuse_ready        = variant == 0;
        d.refuse_reset        = variant == 1;
        const G2DStatus start = queue.start(d.io(), d.ring, d.context, d.status);
        if (variant < 2)
            assert(start == G2D_TIMED_OUT);
        else
        {
            assert(start == G2D_OK);
            d.lose_mode_on_submit = variant == 2;
            assert(queue.submit(nullptr, 0, {83, 1}) == G2D_PENDING); // Ambiguous ELSP remains accepted.
            if (variant == 3) d.clock += G2D_DEVICE_TIMEOUT_NS;
            if (variant == 4) d.event(0x18, 99);
            if (variant == 5) *static_cast<uint64_t *>(d.status.memory.data) = 99;
            if (variant == 6) d.event(2, 1);
            assert(queue.poll({83, 1}) == (variant == 3 ? G2D_TIMED_OUT : G2D_DEVICE_LOST));
        }
        const auto writes = d.writes.size();
        assert(queue.stop() == G2D_DEVICE_LOST && d.writes.size() == writes); // No speculative reset/free on fault.
    }
}
} // namespace

int main()
{
    frames_and_retirement();
    admission_and_rejection();
    faults();
    std::puts("Skylake Execlists: 512 native streams, logical contexts, CSB wrap/ack, three-part retirement and "
              "quarantine passed");
}
