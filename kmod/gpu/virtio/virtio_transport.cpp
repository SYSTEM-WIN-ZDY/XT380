#include "virtio_transport.h"

namespace gpu {
namespace {
constexpr uint64_t kRenderStatusIntervalNs = 8000000;

uint32_t read(volatile uint8_t *base, unsigned offset, unsigned width)
{
    if (width == 1) return base[offset];
    if (width == 2) return *reinterpret_cast<volatile uint16_t *>(base + offset);
    return *reinterpret_cast<volatile uint32_t *>(base + offset);
}

void write(volatile uint8_t *base, unsigned offset, unsigned width, uint32_t value)
{
    if (width == 1)
        base[offset] = uint8_t(value);
    else if (width == 2)
        *reinterpret_cast<volatile uint16_t *>(base + offset) = uint16_t(value);
    else
        *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
}

void address(volatile uint8_t *base, unsigned offset, uint64_t value)
{
    write(base, offset, 4, uint32_t(value));
    write(base, offset + 4, 4, uint32_t(value >> 32));
}

uint8_t pci_byte(const GpuPciDevice &pci, unsigned offset)
{
    return uint8_t(gpu_pci_read32(&pci, offset & ~3U) >> ((offset & 3) * 8));
}
} // namespace

G2DStatus VirtioTransport::discover()
{
    uint64_t visited = 0;
    unsigned cap     = pci_byte(pci_, 0x34);
    for (unsigned count = 0; cap && count < 48; ++count)
    {
        if (cap < 0x40 || cap > 0xfc || (cap & 3) || (visited & (1ULL << (cap / 4)))) return G2D_INVALID;
        visited |= 1ULL << (cap / 4);
        if (pci_byte(pci_, cap) == 9)
        {
            unsigned length = pci_byte(pci_, cap + 2);
            if (length < 16 || cap + length > 256) return G2D_INVALID;
            unsigned type = pci_byte(pci_, cap + 3), bar = pci_byte(pci_, cap + 4);
            uint32_t offset = gpu_pci_read32(&pci_, cap + 8), bytes = gpu_pci_read32(&pci_, cap + 12);
            unsigned minimum = type == 1 ? 56 : type == 2 ? 2 : type == 4 ? 16 : 0;
            if (minimum)
            {
                if (bytes < minimum || (offset & 3) || (type == 2 && length < 20)) return G2D_INVALID;
                void     *mapped = nullptr;
                G2DStatus status = gpu_mmio_map(&pci_, bar, offset, bytes, &mapped);
                if (status != G2D_OK) return status;
                if (type == 1)
                {
                    if (common_) return G2D_INVALID;
                    common_ = static_cast<volatile uint8_t *>(mapped);
                }
                else if (type == 2)
                {
                    if (notify_) return G2D_INVALID;
                    notify_            = static_cast<volatile uint8_t *>(mapped);
                    notify_bytes_      = bytes;
                    notify_multiplier_ = gpu_pci_read32(&pci_, cap + 16);
                }
                else
                {
                    if (config_) return G2D_INVALID;
                    config_       = static_cast<volatile uint8_t *>(mapped);
                    config_bytes_ = bytes;
                }
            }
        }
        cap = pci_byte(pci_, cap + 1);
    }
    return cap || !common_ || !notify_ || !config_ ? G2D_INVALID : G2D_OK;
}

G2DStatus VirtioTransport::initialize(const GpuPciDevice &pci, uint64_t required, uint64_t optional)
{
    if (live_ || common_ || pci.vendor != 0x1af4 || pci.device != 0x1050) return G2D_INVALID;
    stats_           = {};
    pci_             = pci;
    G2DStatus status = discover();
    if (status != G2D_OK) return status;
    for (unsigned index = 0; index < 6; ++index)
        bar_registers_[index] = gpu_pci_read32(&pci_, 0x10 + index * 4);
    bound_ = true;
    // Only command bits are written; upper status bits are W1C. This polling transport masks INTx
    // and leaves MSI-X vectors unassigned. No IRQ path allocates, renders, or waits.
    gpu_pci_write32(&pci_, 4, (gpu_pci_read32(&pci_, 4) & 0xffff) | 0x406);
    status = stop();
    if (status != G2D_OK) return status;
    return activate(required, optional);
}

G2DStatus VirtioTransport::restart(uint64_t required, uint64_t optional)
{
    if (!bound_ || !common_) return G2D_INVALID;
    if (live_) return G2D_BUSY;
    if (!reset_acknowledged_) return G2D_DEVICE_LOST;
    // Do not renegotiate through stale MMIO after removal/reassignment. Hotplug
    // and BAR relocation require a separate owner, rather than an implicit rebind.
    if (gpu_pci_read32(&pci_, 0) != (uint32_t(pci_.device) << 16 | pci_.vendor)) return G2D_DEVICE_LOST;
    for (unsigned index = 0; index < 6; ++index)
        if (gpu_pci_read32(&pci_, 0x10 + index * 4) != bar_registers_[index]) return G2D_DEVICE_LOST;
    if (read(common_, 20, 1)) return G2D_BUSY;
    return activate(required, optional);
}

G2DStatus VirtioTransport::activate(uint64_t required, uint64_t optional)
{
    reset_acknowledged_ = false;
    features_           = 0;
    G2DStatus status    = G2D_OK;
    write(common_, 20, 1, 3); // ACKNOWLEDGE | DRIVER
    write(common_, 0, 4, 0);
    uint64_t offered = read(common_, 4, 4);
    write(common_, 0, 4, 1);
    offered  |= uint64_t(read(common_, 4, 4)) << 32;
    required |= 1ULL << 32; // VERSION_1; no legacy layout/endian behavior.
    if ((offered & required) != required) return G2D_UNSUPPORTED;
    features_ = required | (offered & optional);
    write(common_, 8, 4, 0);
    write(common_, 12, 4, uint32_t(features_));
    write(common_, 8, 4, 1);
    write(common_, 12, 4, uint32_t(features_ >> 32));
    write(common_, 20, 1, 11); // FEATURES_OK
    if (!(read(common_, 20, 1) & 8)) return G2D_UNSUPPORTED;
    write(common_, 16, 2, 0xffff);
    for (unsigned index = 0; index < 2; ++index)
    {
        write(common_, 22, 2, index);
        uint32_t maximum = read(common_, 24, 2);
        if (read(common_, 28, 2) || maximum < 2)
        {
            status = G2D_INVALID;
            break;
        }
        uint16_t size = 2;
        while (uint32_t(size) * 2 <= maximum && size * 2 <= SplitQueue::kMaxSize)
            size *= 2;
        status = queues_[index].initialize(size);
        if (status != G2D_OK) break;
        uint64_t notify = uint64_t(read(common_, 30, 2)) * notify_multiplier_;
        if (notify > notify_bytes_ - 2 || (notify & 1))
        {
            status = G2D_INVALID;
            break;
        }
        notify_offset_[index] = uint32_t(notify);
        write(common_, 24, 2, size);
        write(common_, 26, 2, 0xffff);
        address(common_, 32, queues_[index].descriptors());
        address(common_, 40, queues_[index].available());
        address(common_, 48, queues_[index].used());
        __atomic_thread_fence(__ATOMIC_RELEASE);
        write(common_, 28, 2, 1);
    }
    if (status != G2D_OK)
    {
        // If reset fails, the object and all pages must remain boot-lived.
        G2DStatus stopped = stop();
        return stopped == G2D_OK ? status : stopped;
    }
    write(common_, 20, 1, 15); // DRIVER_OK
    live_ = (read(common_, 20, 1) & 0xc4) == 4;
    if (!live_)
    {
        stop();
        return G2D_DEVICE_LOST;
    }
    return G2D_OK;
}

G2DStatus VirtioTransport::submit(uint16_t queue, const void *request, uint32_t bytes, uint32_t response_bytes,
                                  uint64_t *token)
{
    if (!live_ || queue >= 2 || (read(common_, 20, 1) & 0xc0)) return G2D_DEVICE_LOST;
    G2DStatus status = queues_[queue].submit(request, bytes, response_bytes, token);
    if (status != G2D_OK) return status;
    ++stats_.requests;
    write(notify_, notify_offset_[queue], 2, queue);
    ++stats_.notifications;
    return G2D_OK;
}

G2DStatus VirtioTransport::collect(uint16_t queue, uint64_t token, void *response, uint32_t capacity, uint32_t *bytes)
{
    if (!live_ || queue >= 2 || (read(common_, 20, 1) & 0xc0)) return G2D_DEVICE_LOST;
    return queues_[queue].collect(token, response, capacity, bytes);
}

G2DStatus VirtioTransport::exchange(const void *request, uint32_t bytes, void *response, uint32_t capacity,
                                    uint32_t *received, uint64_t timeout_ns, VirtioReplyWait wait)
{
    uint64_t  token;
    G2DStatus status = submit(0, request, bytes, capacity, &token);
    if (status != G2D_OK) return status;
    uint64_t started = gpu_now_ns();
    if (wait == VirtioReplyWait::FencedRender)
        return wait_render_reply(token, response, capacity, received, started, timeout_ns);
    if (wait == VirtioReplyWait::Scanout)
    {
        // SET_SCANOUT usually returns before a timed sleep would resume. Check
        // only the coherent used ring in this short window, without PCI MMIO
        // on each iteration. Keep the CPU preemptible and bound both elapsed
        // time and probe count before returning to ordinary timed polling.
        constexpr uint64_t kQuickReplyNs = 750000;
        const uint64_t budget = timeout_ns < kQuickReplyNs ? timeout_ns : kQuickReplyNs;
        for (unsigned attempt = 0; attempt < 4096 && budget; ++attempt)
        {
            if (queues_[0].completion_visible() || gpu_now_ns() - started >= budget) break;
            for (unsigned pause = 0; pause < 8; ++pause) __asm__ volatile("pause");
        }
    }
    for (;;)
    {
        status = collect(0, token, response, capacity, received);
        if (status != G2D_PENDING) return status;
        if (gpu_now_ns() - started >= timeout_ns) return G2D_TIMED_OUT;
        gpu_sleep_ns(100000ULL);
    }
}

G2DStatus VirtioTransport::wait_render_reply(uint64_t token, void *response, uint32_t capacity, uint32_t *received,
                                            uint64_t started, uint64_t timeout_ns)
{
    ++stats_.render_waits;
    uint64_t last_status = started;
    for (;;)
    {
        if (!live_) return G2D_DEVICE_LOST;
        // DMA publishes reply visibility through the used index. Validate
        // device health before collecting it and periodically while idle.
        const bool ready = kRenderStatusIntervalNs && queues_[0].completion_visible();
        uint64_t now = kRenderStatusIntervalNs && !ready ? gpu_now_ns() : started;
        if (!kRenderStatusIntervalNs || ready || now - last_status >= kRenderStatusIntervalNs ||
            now - started >= timeout_ns)
        {
            ++stats_.render_status_reads;
            const G2DStatus status = collect(0, token, response, capacity, received);
            if (status != G2D_PENDING) return status;
            now = gpu_now_ns();
            last_status = now;
        }
        if (now - started >= timeout_ns) return G2D_TIMED_OUT;
        ++stats_.render_sleeps;
        gpu_sleep_ns(100000ULL);
    }
}

G2DStatus VirtioTransport::exchange_batch(const void *requests, uint32_t request_bytes, void *responses,
                                          uint32_t response_bytes, uint32_t count)
{
    constexpr uint32_t max_slots = SplitQueue::kMaxSize / 2;
    if (!requests || !responses || !count || count > max_slots) return G2D_INVALID;
    auto &control = queues_[0];
    const uint32_t slots = control.size() / 2;
    if (!slots) return G2D_DEVICE_LOST;
    const auto *request = static_cast<const uint8_t *>(requests);
    auto *response = static_cast<uint8_t *>(responses);
    const uint64_t started = gpu_now_ns();
    for (uint32_t first = 0; first < count;)
    {
        if (!live_ || (read(common_, 20, 1) & 0xc0)) return G2D_DEVICE_LOST;
        const uint32_t remaining = count - first;
        const uint32_t group = remaining < slots ? remaining : slots;
        uint64_t tokens[max_slots];
        for (uint32_t i = 0; i < group; ++i)
        {
            const G2DStatus status = control.submit(request, request_bytes, response_bytes, &tokens[i]);
            // The peer can observe a published prefix even before notification.
            // Leave that DMA owned until the caller acknowledges a reset.
            if (status != G2D_OK) return first || i ? G2D_DEVICE_LOST : status;
            ++stats_.requests;
            request += request_bytes;
        }
        ++stats_.batch_groups;
        stats_.batch_requests += group;
        write(notify_, notify_offset_[0], 2, 0);
        ++stats_.notifications;
        for (uint32_t i = 0; i < group; ++i)
        {
            uint32_t received = 0;
            G2DStatus status;
            for (;;)
            {
                status = collect(0, tokens[i], response, response_bytes, &received);
                if (status != G2D_PENDING) break;
                if (gpu_now_ns() - started >= G2D_DEVICE_TIMEOUT_NS) return G2D_TIMED_OUT;
                gpu_sleep_ns(100000ULL);
            }
            if (status != G2D_OK || received != response_bytes) return G2D_DEVICE_LOST;
            response += response_bytes;
        }
        first += group;
    }
    return G2D_OK;
}

G2DStatus VirtioTransport::exchange_batchv(const VirtioBatchRequest *requests, uint32_t count)
{
    constexpr uint32_t max_slots = SplitQueue::kMaxSize / 2;
    if (!requests || !count || count > max_slots) return G2D_INVALID;
    // Validate the complete batch before publishing any descriptor. A late
    // malformed item must not leave an accepted prefix owned by the device.
    for (uint32_t index = 0; index < count; ++index)
    {
        const auto &item = requests[index];
        if (!item.request || !item.request_bytes || item.request_bytes > 16U * 1024 * 1024 || !item.response ||
            !item.response_bytes || item.response_bytes > 1024U * 1024)
            return G2D_INVALID;
    }
    auto &control = queues_[0];
    const uint32_t slots = control.size() / 2;
    if (!slots) return G2D_DEVICE_LOST;

    const uint64_t started = gpu_now_ns();
    for (uint32_t first = 0; first < count;)
    {
        if (!live_ || (read(common_, 20, 1) & 0xc0)) return G2D_DEVICE_LOST;
        const uint32_t remaining = count - first;
        const uint32_t group     = remaining < slots ? remaining : slots;
        uint64_t      tokens[max_slots]{};
        for (uint32_t i = 0; i < group; ++i)
        {
            const auto &item = requests[first + i];
            const G2DStatus status = control.submit(item.request, item.request_bytes, item.response_bytes,
                                                    &tokens[i]);
            // A busy queue before publication is retryable. Once a prefix is
            // visible, preserving the outstanding DMA is the only safe choice.
            if (status != G2D_OK) return first || i ? G2D_DEVICE_LOST : status;
            ++stats_.requests;
        }
        ++stats_.batch_groups;
        stats_.batch_requests += group;
        write(notify_, notify_offset_[0], 2, 0);
        ++stats_.notifications;
        for (uint32_t i = 0; i < group; ++i)
        {
            const auto &item = requests[first + i];
            uint32_t    received = 0;
            G2DStatus    status;
            for (;;)
            {
                status = collect(0, tokens[i], item.response, item.response_bytes, &received);
                if (status != G2D_PENDING) break;
                if (gpu_now_ns() - started >= G2D_DEVICE_TIMEOUT_NS) return G2D_TIMED_OUT;
                gpu_sleep_ns(100000ULL);
            }
            if (status != G2D_OK || received != item.response_bytes) return G2D_DEVICE_LOST;
        }
        first += group;
    }
    return G2D_OK;
}

G2DStatus VirtioTransport::stop()
{
    if (!common_) return G2D_INVALID;
    live_               = false;
    reset_acknowledged_ = false;
    write(common_, 20, 1, 0);
    uint64_t start = gpu_now_ns();
    while (read(common_, 20, 1))
    {
        if (gpu_now_ns() - start >= G2D_DEVICE_TIMEOUT_NS) return G2D_TIMED_OUT;
        gpu_sleep_ns(100000ULL);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (auto &queue : queues_)
        queue.release_after_reset();
    reset_acknowledged_ = true;
    return G2D_OK;
}

G2DStatus VirtioTransport::config32(uint32_t offset, uint32_t *value) const
{
    if (!config_ || !value || (offset & 3) || offset > config_bytes_ - 4) return G2D_INVALID;
    for (unsigned attempt = 0; attempt < 16; ++attempt)
    {
        uint32_t generation = read(common_, 21, 1);
        *value              = read(config_, offset, 4);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (read(common_, 21, 1) == generation) return G2D_OK;
    }
    return G2D_BUSY;
}
} // namespace gpu
