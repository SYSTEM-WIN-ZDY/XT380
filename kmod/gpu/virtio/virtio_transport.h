#pragma once

#include "split_queue.h"
#include <graphics/accel2d_queue.h>

namespace gpu {
// A small ordered group of control-queue requests. The transport copies each
// request into its own DMA slot before returning, so callers may use stack
// storage for both the request and response while the group is in flight.
// Requests are still processed in array order and keep independent replies.
struct VirtioBatchRequest
{
    const void *request;
    uint32_t    request_bytes;
    void       *response;
    uint32_t    response_bytes;
};

// Transport-local counters used to validate render-node batching in a guest
// trace. They are reset when a device is initialized and do not cross the
// userspace ABI.
struct VirtioTransportStats
{
    uint64_t requests{};
    uint64_t notifications{};
    uint64_t batch_groups{};
    uint64_t batch_requests{};
    uint64_t render_waits{};
    uint64_t render_status_reads{};
    uint64_t render_sleeps{};
};

enum class VirtioReplyWait : uint8_t { Timed, Scanout, FencedRender };

class VirtioTransport {
  public:
    G2DStatus initialize(const GpuPciDevice &pci, uint64_t required, uint64_t optional);
    // Reuse the already discovered primary device only after acknowledged stop.
    // The owner must have retired every old resource and must remain exclusive.
    // Restart never resets an active owner or treats a failed reset as stopped.
    G2DStatus restart(uint64_t required, uint64_t optional);
    G2DStatus submit(uint16_t queue, const void *request, uint32_t bytes, uint32_t response_bytes, uint64_t *token);
    G2DStatus collect(uint16_t queue, uint64_t token, void *response, uint32_t capacity, uint32_t *bytes);
    G2DStatus exchange(const void *request, uint32_t bytes, void *response, uint32_t capacity, uint32_t *received,
                       uint64_t timeout_ns = G2D_DEVICE_TIMEOUT_NS, VirtioReplyWait wait = VirtioReplyWait::Timed);
    // Equally sized control requests and replies. Notify once per group of
    // available descriptors and retire every response before returning OK.
    G2DStatus exchange_batch(const void *requests, uint32_t request_bytes, void *responses, uint32_t response_bytes,
                             uint32_t count);
    // Ordered variant for a small transaction whose request/reply sizes differ.
    // A transport failure after a prefix was published leaves the device in the
    // same unrecoverable state as exchange_batch().
    G2DStatus exchange_batchv(const VirtioBatchRequest *requests, uint32_t count);
    // Reset acknowledgement is the only reclamation proof; failure permanently pins DMA.
    G2DStatus stop();
    G2DStatus config32(uint32_t offset, uint32_t *value) const;
    bool      reset_complete() const
    {
        return reset_acknowledged_ && !live_;
    }
    uint64_t features() const
    {
        return features_;
    }
    const GpuPciDevice &pci_device() const
    {
        return pci_;
    }
    VirtioTransportStats stats() const
    {
        return stats_;
    }
    void reset_stats()
    {
        stats_ = {};
    }

  private:
    GpuPciDevice      pci_{};
    volatile uint8_t *common_{}, *notify_{}, *config_{};
    uint32_t          notify_bytes_{}, notify_multiplier_{}, notify_offset_[2]{}, config_bytes_{};
    uint32_t          bar_registers_[6]{};
    uint64_t          features_{};
    VirtioTransportStats stats_{};
    bool              live_{}, bound_{}, reset_acknowledged_{};
    SplitQueue        queues_[2];
    G2DStatus         wait_render_reply(uint64_t token, void *response, uint32_t capacity, uint32_t *received,
                                        uint64_t started, uint64_t timeout_ns);
    G2DStatus         discover();
    G2DStatus         activate(uint64_t required, uint64_t optional);
};
} // namespace gpu
