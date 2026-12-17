// Exercise production reset and restart admission with independent device status
// updates. Positive PCI negotiation and VirGL execution are tested in QEMU.
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

#define private public
#include "../kmod/gpu/virtio/virtio_gpu.h"
#undef private

namespace {
volatile uint8_t                    *common;
uint64_t                             now, next_address = 0x100000;
unsigned                             sleeps, acknowledge_after, allocations, releases;
bool                                 resetting;
gpu::SplitQueue                     *reply_queue;
unsigned                             reply_after;
bool                                 lose_device;
std::array<uint32_t, 64>             pci{};
std::unordered_map<void *, uint64_t> live;

void publish_reply()
{
    auto &queue = *reply_queue;
    auto &slot = queue.slots_[0];
    assert(slot.live && queue.outstanding_ == 1);
    auto &packet = slot.transient.data ? slot.transient : slot.cached;
    const uint32_t value = 0x12345678;
    std::memcpy(static_cast<uint8_t *>(packet.data) + slot.response_offset, &value, sizeof(value));
    auto *used = reinterpret_cast<uint16_t *>(static_cast<uint8_t *>(queue.ring_.data) + queue.used_offset_);
    auto *element = reinterpret_cast<uint32_t *>(used + 2);
    element[0] = 0;
    element[1] = sizeof(value);
    if (lose_device) common[20] |= 0x40;
    __atomic_store_n(used + 1, uint16_t(1), __ATOMIC_RELEASE);
    reply_queue = nullptr;
}

void status_update()
{
    if (resetting) common[20] = sleeps >= acknowledge_after ? 0 : 0x40;
}

gpu::VirtioResource *resource(bool exposed, uint64_t bytes = 4096)
{
    auto *result = static_cast<gpu::VirtioResource *>(std::calloc(1, sizeof(gpu::VirtioResource)));
    assert(result && gpu_dma_allocate(bytes, &result->backing) == G2D_OK);
    result->id      = exposed ? 17 : 19;
    result->exposed = exposed;
    return result;
}

struct Device
{
    gpu::VirtioGpu gpu;
    alignas(64) std::array<uint8_t, 256> registers{};

    Device()
    {
        common = registers.data();
        pci.fill(0);
        pci[0]                = 0x10501af4;
        auto &transport       = gpu.transport_;
        transport.common_     = common;
        transport.pci_.vendor = 0x1af4;
        transport.pci_.device = 0x1050;
        transport.bound_      = true;
        transport.live_       = true;
        registers[20]         = 15;
        gpu.stopped_          = false;
        gpu.healthy_          = true;
    }

    void reset_behavior(unsigned delay)
    {
        now = sleeps      = 0;
        acknowledge_after = delay;
        resetting         = true;
    }
};
} // namespace

extern "C" uint64_t gpu_now_ns()
{
    status_update();
    return now;
}

extern "C" void gpu_sleep_ns(uint64_t duration)
{
    assert(duration == 100000);
    now += 1000000;
    ++sleeps;
    if (reply_queue && sleeps == reply_after) publish_reply();
    status_update();
}

extern "C" G2DStatus gpu_dma_allocate(uint64_t bytes, GpuDmaBuffer *buffer)
{
    void *data = nullptr;
    assert(posix_memalign(&data, 4096, (bytes + 4095) & ~4095ULL) == 0);
    std::memset(data, 0, (bytes + 4095) & ~4095ULL);
    *buffer       = {next_address, bytes, data};
    next_address += 0x100000;
    assert(live.emplace(data, bytes).second);
    ++allocations;
    return G2D_OK;
}

extern "C" void gpu_dma_release(GpuDmaBuffer *buffer)
{
    if (!buffer->data) return;
    assert(common && !common[20]); // No DMA reclamation before the device's reset acknowledgement.
    assert(live.erase(buffer->data) == 1);
    std::free(buffer->data);
    *buffer = {};
    ++releases;
}

extern "C" uint32_t gpu_pci_read32(const GpuPciDevice *, uint32_t offset)
{
    assert(!(offset & 3) && offset < 256);
    return pci[offset / 4];
}

extern "C" void gpu_pci_write32(const GpuPciDevice *, uint32_t, uint32_t)
{
    assert(false && "Restart does not discover or reassign a PCI device");
}

extern "C" G2DStatus gpu_mmio_map(const GpuPciDevice *, uint32_t, uint64_t, uint64_t, void **)
{
    assert(false && "Restart reuses the validated binding");
    return G2D_UNSUPPORTED;
}

void write_serial_fmt(const char *, ...) {}

namespace {
void reset_quarantine_and_handles()
{
    Device         d;
    auto          &transport = d.gpu.transport_;
    uint64_t       old_tokens[2]{};
    const uint32_t request[]{0x100, 0, 0, 0, 0, 0};
    for (unsigned i = 0; i < 2; ++i)
    {
        assert(transport.queues_[i].initialize(4) == G2D_OK);
        assert(transport.queues_[i].submit(request, sizeof(request), 24, &old_tokens[i]) == G2D_OK);
    }
    auto *published = resource(true), *orphan = resource(false);
    published->next            = orphan;
    d.gpu.resources_           = published;
    d.gpu.capset_              = std::malloc(128);
    d.gpu.capset_bytes_        = 128;
    d.gpu.pending_token_       = old_tokens[0];
    d.gpu.pending_fence_       = 91;
    d.gpu.pending_ticket_      = {7, 19};
    d.gpu.context_             = 1;
    d.gpu.contexts_            = 3;
    d.gpu.next_resource_       = 519;
    d.gpu.next_fence_          = 93;
    const auto outstanding     = live.size();
    const auto previous_frees  = releases;
    const auto previous_allocs = allocations;
    d.reset_behavior(1000000);
    assert(d.gpu.stop() == G2D_TIMED_OUT && !d.gpu.healthy_ && !d.gpu.stopped_);
    assert(live.size() == outstanding && releases == previous_frees && allocations == previous_allocs);
    assert(d.gpu.resources_ == published && published->next == orphan && d.gpu.capset_);
    assert(d.gpu.pending_token_ && d.gpu.pending_ticket_.sequence == 19 && d.gpu.contexts_ == 3);
    assert(d.gpu.restart() == G2D_BUSY && !transport.reset_complete());
    // A late zero read alone is not the software owner's acknowledged stop.
    resetting  = false;
    common[20] = 0;
    assert(transport.restart(0, 1) == G2D_DEVICE_LOST && live.size() == outstanding);
    d.reset_behavior(3);
    assert(d.gpu.stop() == G2D_OK && sleeps == 3 && transport.reset_complete());
    resetting = false;
    assert(d.gpu.stopped_ && !d.gpu.capset_ && !d.gpu.pending_token_ && !d.gpu.pending_fence_);
    assert(!d.gpu.pending_ticket_.sequence && !d.gpu.pending_ticket_.device_generation && !d.gpu.contexts_);
    assert(d.gpu.next_resource_ == 519 && d.gpu.next_fence_ == 93);
    assert(live.size() == 2 && d.gpu.resources_ == published && published->next == orphan);
    assert(d.gpu.poll({7, 19}) == G2D_INVALID);
    assert(d.gpu.restart() == G2D_BUSY && live.size() == 2);
    d.gpu.release(published);
    assert(d.gpu.resources_ == orphan && live.size() == 1);
    // Orphan backing may be freed only after acknowledged reset and after any
    // nested release callback has returned. A removed device still cannot restart.
    pci[0] = 0xffffffffU;
    assert(d.gpu.restart() == G2D_DEVICE_LOST && !d.gpu.resources_ && live.empty());
    pci[0] = 0x10501af4;
    // This register-only fixture offers no VERSION_1. Renegotiation must reject
    // it before queue publication, and another attempt requires explicit stop.
    assert(d.gpu.restart() == G2D_UNSUPPORTED && !transport.reset_complete() && common[20] == 3);
    assert(d.gpu.restart() == G2D_DEVICE_LOST && live.empty());
    d.reset_behavior(0);
    assert(d.gpu.stop() == G2D_OK);
    resetting = false;
    // The restarted queues retain their monotonic token namespace.
    for (unsigned i = 0; i < 2; ++i)
    {
        auto &queue = transport.queues_[i];
        assert(queue.initialize(4) == G2D_OK);
        uint64_t next{};
        assert(queue.submit(request, sizeof(request), 24, &next) == G2D_OK && next > old_tokens[i]);
        uint32_t response[6]{}, bytes{};
        assert(queue.collect(old_tokens[i], response, sizeof(response), &bytes) == G2D_INVALID);
    }
    d.reset_behavior(0);
    assert(d.gpu.stop() == G2D_OK && live.empty());
    resetting = false;
}

void admission()
{
    gpu::VirtioTransport cold;
    assert(cold.restart(0, 1) == G2D_INVALID);
    Device d;
    assert(d.gpu.transport_.restart(0, 1) == G2D_BUSY && common[20] == 15);
    d.reset_behavior(0);
    assert(d.gpu.stop() == G2D_OK);
    resetting = false;
    for (unsigned bar = 0; bar < 6; ++bar)
    {
        pci[4 + bar] = 0x80000000;
        assert(d.gpu.transport_.restart(0, 1) == G2D_DEVICE_LOST && !common[20]);
        pci[4 + bar] = 0;
    }
    common[20] = 15; // Another owner is active; never reset it implicitly.
    assert(d.gpu.transport_.restart(0, 1) == G2D_BUSY && common[20] == 15);
    common[20] = 0;
}

void capture_cache_bounds_and_reset()
{
    constexpr uint64_t mib = 1024 * 1024;
    for (bool fill_slots : {false, true})
    {
        Device d;
        d.gpu.capture_reuse_enabled_ = true;
        auto capture = [&](uint64_t bytes) {
            auto *target           = resource(true, bytes);
            target->capture_target = true;
            target->next           = d.gpu.resources_;
            d.gpu.resources_       = target;
            return target;
        };
        if (fill_slots)
        {
            for (unsigned i = 0; i < 4; ++i)
                assert(d.gpu.cache_capture_target(capture(mib)));
        }
        else
        {
            assert(d.gpu.cache_capture_target(capture(6 * mib)));
            assert(d.gpu.cache_capture_target(capture(2 * mib)));
        }

        auto *client = capture(4096);
        assert(!d.gpu.cache_capture_target(client));
        const auto pinned = live.size();
        d.reset_behavior(1000000);
        assert(d.gpu.stop() == G2D_TIMED_OUT && live.size() == pinned && !d.gpu.stopped_);

        d.reset_behavior(3);
        if (fill_slots)
            d.gpu.retire_capture_spares(); // release() enters stop() after a transport failure.
        else
            assert(d.gpu.stop() == G2D_OK);
        assert(d.gpu.stopped_ && !d.gpu.capture_spares_ && live.size() == 1);
        assert(d.gpu.resources_ == client && !client->next);
        d.gpu.release(client);
        assert(live.empty());
        resetting = false;
    }
}

void render_reply_wait()
{
    for (unsigned scenario = 0; scenario < 4; ++scenario)
    {
        Device d;
        auto &transport = d.gpu.transport_;
        auto &queue = transport.queues_[0];
        assert(queue.initialize(4) == G2D_OK);
        const uint32_t request = 0x207;
        uint64_t token = 0;
        assert(queue.submit(&request, sizeof(request), sizeof(uint32_t), &token) == G2D_OK);
        now = sleeps = 0;
        reply_queue = scenario < 2 ? &queue : nullptr;
        reply_after = 3;
        lose_device = scenario == 1;
        if (scenario == 2) common[20] |= 0x40;
        uint32_t response = 0, bytes = 0;
        const uint64_t timeout = scenario == 3 ? 5000000 : 14000000;
        const auto result = transport.wait_render_reply(token, &response, sizeof(response), &bytes, 0, timeout);
        const auto stats = transport.stats();
        assert(stats.render_waits == 1 && stats.render_status_reads == 1);
        if (scenario == 0)
            assert(result == G2D_OK && response == 0x12345678 && bytes == sizeof(response) && sleeps == 3);
        else if (scenario == 1)
            assert(result == G2D_DEVICE_LOST && queue.completion_visible() && sleeps == 3);
        else if (scenario == 2)
            assert(result == G2D_DEVICE_LOST && sleeps == 8);
        else
            assert(result == G2D_TIMED_OUT && sleeps == 5);
        assert(stats.render_sleeps == sleeps);
        d.reset_behavior(0);
        assert(transport.stop() == G2D_OK && live.empty());
        resetting = false;
    }
}

void nested_release()
{
    Device d;
    auto  *orphan    = resource(false);
    d.gpu.resources_ = orphan;
    d.gpu.healthy_   = false;
    d.reset_behavior(3);
    // release owns its CPU wrapper across a nested stop. Even an unpublished
    // failed-create orphan must not be reclaimed inside that stop callback.
    d.gpu.release(orphan);
    assert(d.gpu.stopped_ && d.gpu.transport_.reset_complete() && !d.gpu.resources_ && live.empty());
    resetting = false;
}

} // namespace

int main()
{
    reset_quarantine_and_handles();
    admission();
    nested_release();
    capture_cache_bounds_and_reset();
    render_reply_wait();
    assert(live.empty());
    std::puts("VirtIO restart: reset acknowledgement, failed-reset quarantine, old handles/tokens, orphans and PCI "
              "binding guards passed");
}
