#include "split_queue.h"

extern "C" void *memcpy(void *, const void *, __SIZE_TYPE__);
extern "C" void *memset(void *, int, __SIZE_TYPE__);

namespace gpu {
namespace {
constexpr uint64_t kPacketPageBytes = 4096;

struct Descriptor
{
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
};

struct UsedElement
{
    uint32_t id, length;
};
static_assert(sizeof(Descriptor) == 16 && sizeof(UsedElement) == 8, "VirtIO wire layout");
} // namespace

G2DStatus SplitQueue::initialize(uint16_t size)
{
    if (ring_.data || size < 2 || size > kMaxSize || (size & (size - 1))) return G2D_INVALID;
    available_offset_ = sizeof(Descriptor) * size;
    used_offset_      = (available_offset_ + (3U + size) * 2 + 3) & ~3U;
    G2DStatus status  = gpu_dma_allocate(used_offset_ + 6 + sizeof(UsedElement) * size, &ring_);
    if (status != G2D_OK) return status;
    size_       = size;
    auto *avail = reinterpret_cast<uint16_t *>(static_cast<uint8_t *>(ring_.data) + available_offset_);
    avail[0]    = 1; // NO_INTERRUPT. No interrupt-dependent progress or event-index negotiation.
    return G2D_OK;
}

bool SplitQueue::completion_visible() const
{
    if (!ring_.data) return false;
    const auto *used = reinterpret_cast<const volatile uint16_t *>(
        static_cast<const uint8_t *>(ring_.data) + used_offset_);
    return __atomic_load_n(used + 1, __ATOMIC_ACQUIRE) != consumer_;
}

G2DStatus SplitQueue::reap()
{
    if (failed_) return G2D_DEVICE_LOST;
    auto    *base     = static_cast<uint8_t *>(ring_.data);
    auto    *used     = reinterpret_cast<volatile uint16_t *>(base + used_offset_);
    uint16_t produced = __atomic_load_n(used + 1, __ATOMIC_ACQUIRE);
    if (uint16_t(produced - consumer_) > outstanding_)
    {
        failed_ = true;
        return G2D_DEVICE_LOST;
    }
    auto *elements = reinterpret_cast<volatile UsedElement *>(base + used_offset_ + 4);
    while (consumer_ != produced)
    {
        uint32_t id     = elements[consumer_ % size_].id;
        uint32_t length = elements[consumer_ % size_].length;
        if (id >= size_ || (id & 1) || !slots_[id / 2].live || slots_[id / 2].done || length > slots_[id / 2].capacity)
        {
            failed_ = true;
            return G2D_DEVICE_LOST;
        }
        Slot &slot  = slots_[id / 2];
        slot.length = length;
        slot.done   = true;
        ++consumer_;
        --outstanding_;
    }
    return G2D_OK;
}

G2DStatus SplitQueue::submit(const void *request, uint32_t bytes, uint32_t response_bytes, uint64_t *token)
{
    if (!token) return G2D_INVALID;
    *token = 0;
    if (!ring_.data || !request || !bytes || !response_bytes || bytes > 16U * 1024 * 1024 ||
        response_bytes > 1024U * 1024)
        return G2D_INVALID;
    G2DStatus status = reap();
    if (status != G2D_OK) return status;
    unsigned index = 0;
    for (; index < size_ / 2 && slots_[index].live; ++index) {}
    if (index == size_ / 2) return G2D_BUSY;
    if (next_token_ == uint64_t(-1)) return G2D_DEVICE_LOST;
    Slot          &slot            = slots_[index];
    const uint32_t response_offset = (bytes + 7) & ~7U;
    const uint64_t packet_bytes    = uint64_t(response_offset) + response_bytes;
    const bool     short_request   = packet_bytes <= kPacketPageBytes;
    GpuDmaBuffer  &storage         = short_request ? slot.cached : slot.transient;
    if (!storage.data)
    {
        status = gpu_dma_allocate(short_request ? kPacketPageBytes : packet_bytes, &storage);
        if (status != G2D_OK) return status;
    }
    else
    {
        // Collected slots are idle. Clear the reused response before publishing
        // a new request so it starts with the same contents as a fresh buffer.
        memset(static_cast<uint8_t *>(storage.data) + response_offset, 0, response_bytes);
    }
    memcpy(storage.data, request, bytes);
    slot.token           = ++next_token_;
    slot.response_offset = response_offset;
    slot.capacity        = response_bytes;
    slot.length          = 0;
    slot.live            = true;
    slot.done            = false;
    auto    *desc        = static_cast<Descriptor *>(ring_.data);
    unsigned head        = index * 2;
    desc[head]           = {storage.physical, bytes, 1, uint16_t(head + 1)};
    desc[head + 1]       = {storage.physical + response_offset, response_bytes, 2, 0};
    auto *avail = reinterpret_cast<volatile uint16_t *>(static_cast<uint8_t *>(ring_.data) + available_offset_);
    avail[2 + producer_ % size_] = uint16_t(head);
    ++outstanding_;
    // Publish request, descriptors, and ring entry before the producer index/notification.
    __atomic_store_n(avail + 1, uint16_t(++producer_), __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *token = slot.token;
    return G2D_OK;
}

G2DStatus SplitQueue::collect(uint64_t token, void *response, uint32_t capacity, uint32_t *bytes)
{
    if (!ring_.data || !token || !response || !bytes) return G2D_INVALID;
    *bytes           = 0;
    G2DStatus status = reap();
    if (status != G2D_OK) return status;
    for (unsigned i = 0; i < size_ / 2; ++i)
    {
        Slot &slot = slots_[i];
        if (!slot.live || slot.token != token) continue;
        if (!slot.done) return G2D_PENDING;
        if (capacity < slot.length) return G2D_INVALID; // Caller may retry with a larger output.
        const auto &storage = slot.transient.data ? slot.transient : slot.cached;
        memcpy(response, static_cast<const uint8_t *>(storage.data) + slot.response_offset, slot.length);
        *bytes = slot.length;
        if (slot.transient.data) gpu_dma_release(&slot.transient);
        slot.live = slot.done = false;
        return G2D_OK;
    }
    return G2D_INVALID;
}

void SplitQueue::release_after_reset()
{
    for (auto &slot : slots_)
    {
        gpu_dma_release(&slot.transient);
        gpu_dma_release(&slot.cached);
        slot = {};
    }
    gpu_dma_release(&ring_);
    size_ = producer_ = consumer_ = outstanding_ = 0;
    failed_                                      = false;
    // Preserve the token sequence: stale callers cannot collect a subsequent request.
}
} // namespace gpu
