#pragma once

#include <graphics/gpu_platform.h>

namespace gpu {
// Original implementation of VirtIO 1.2 split rings, without indirect/event-index features.
// A single preemptible owner drives this queue; DMA is the only concurrent writer.
class SplitQueue {
  public:
    static constexpr uint16_t kMaxSize = 128;
    G2DStatus                 initialize(uint16_t size);
    G2DStatus                 submit(const void *request, uint32_t bytes, uint32_t response_bytes, uint64_t *token);
    G2DStatus                 collect(uint64_t token, void *response, uint32_t capacity, uint32_t *bytes);
    // Cheap DMA progress hint for a bounded wait. Only collect() validates a reply.
    bool                      completion_visible() const;
    // Called only after the transport has acknowledged reset, or before queue publication.
    // Failed reset leaves every queue/request allocation pinned, even after a caller times out.
    void                      release_after_reset();
    uint64_t                  descriptors() const
    {
        return ring_.physical;
    }
    uint64_t available() const
    {
        return ring_.physical + available_offset_;
    }
    uint64_t used() const
    {
        return ring_.physical + used_offset_;
    }
    uint16_t size() const
    {
        return size_;
    }

  private:
    struct Slot
    {
        GpuDmaBuffer cached, transient;
        uint64_t     token;
        uint32_t     response_offset, capacity, length;
        bool         live, done;
    } slots_[kMaxSize / 2]{};
    GpuDmaBuffer ring_{};
    uint64_t     next_token_{};
    uint32_t     available_offset_{}, used_offset_{};
    uint16_t     size_{}, producer_{}, consumer_{}, outstanding_{};
    bool         failed_{};
    G2DStatus    reap();
};
} // namespace gpu
