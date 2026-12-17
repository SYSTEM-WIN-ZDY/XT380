#pragma once

#include "virtio_transport.h"
#include <graphics/accel2d_driver.h>
#include <graphics/accel2d_image.h>
#include <graphics/render_device.h>

namespace gpu {
struct DisplayPatch;

struct VirtioScanoutTiming
{
    uint64_t set_ns, flush_ns;
};

struct VirtioDrawTiming
{
    uint64_t fence, sleep_ns;
    uint32_t sleeps;
};

struct VirtioResource
{
    G2DSurfaceDesc  desc;
    GpuDmaBuffer    backing;
    uint32_t        id;
    uint32_t        render_view[2], sampler_view[2], context_mask;
    bool            three_dimensional, top_origin, exposed, capture_target;
    VirtioResource *next;

    bool matches_layout(const G2DSurfaceDesc &layout) const
    {
        return desc.width == layout.width && desc.height == layout.height && desc.stride_bytes == layout.stride_bytes &&
               desc.format == layout.format && desc.alpha_mode == layout.alpha_mode;
    }
};

class VirtioGpu {
  public:
    G2DStatus start(const GpuPciDevice &pci, bool enable_3d = true);
    // Same PCI binding, after acknowledged reset and release of all old handles.
    G2DStatus restart(bool enable_3d = true);
    // Result of the initial display query after negotiating VirGL. Retained
    // across stop so the display worker can decide after reset acknowledgement.
    bool startup_display_query_timed_out() const
    {
        return startup_display_query_timed_out_;
    }
    G2DStatus open_context(uint32_t id);
    G2DStatus select_context(uint32_t id);
    G2DStatus attach_context(VirtioResource *resource);
    // FIFO/executor only: copy a pinned render resource into private 2D
    // storage. Bindings refer to live render resources through retirement.
    G2DStatus capture_image(const G2DImageSource &source, VirtioResource **resource);
    // FIFO-only handoff after the last user/fence of a private capture retires.
    bool cache_capture_target(VirtioResource *resource);
    // Executor only. A new G2D surface must upload or fully overwrite this
    // private allocation before reading its pixels.
    G2DStatus create_desktop_surface(const G2DSurfaceDesc &desc, VirtioResource **resource);
    bool      cache_desktop_surface(VirtioResource *resource);
    uint32_t  current_context() const
    {
        return context_;
    }
    G2DStatus create(const G2DSurfaceDesc &desc, bool three_dimensional, uint32_t bind, VirtioResource **resource);
    void      release(VirtioResource *resource);
    G2DStatus upload(VirtioResource *resource, const G2DSurfaceView &host, const DisplayPatch *patch = nullptr);
    G2DStatus upload_region(VirtioResource *resource, const G2DSurfaceView &host, const G2DRect &rect);
    G2DStatus upload_regions(VirtioResource *resource, const G2DSurfaceView &host, const G2DRect *regions,
                            uint32_t count);
    G2DStatus download(VirtioResource *resource, const G2DRect &rect, G2DSurfaceView &host);
    G2DStatus present(VirtioResource *resource, uint32_t scanout = 0, VirtioScanoutTiming *timing = nullptr);
    G2DStatus submit_3d(const uint32_t *words, uint32_t count, G2DDriverFence ticket);
    G2DStatus execute_3d(const uint32_t *words, uint32_t count, uint64_t timeout_ns = G2D_DEVICE_TIMEOUT_NS,
                         VirtioDrawTiming *timing = nullptr);
    G2DStatus poll(G2DDriverFence ticket);
    G2DStatus stop();
    // Render-node bridge uses explicit context IDs, never the 2D context selector.
    static G2DStatus render_request(void *device, GfxRenderRequest *request);
    void set_render_online(bool online)
    {
        __atomic_store_n(&render_online_, online, __ATOMIC_RELEASE);
    }
    const GpuPciDevice &pci_device() const
    {
        return transport_.pci_device();
    }
    bool      has_3d() const
    {
        return context_ != 0 && healthy_;
    }
    bool healthy() const
    {
        return healthy_;
    }
    uint32_t width() const
    {
        return width_;
    }
    uint32_t height() const
    {
        return height_;
    }
    uint32_t capset_bytes() const
    {
        return capset_bytes_;
    }
    const uint8_t *capset() const
    {
        return static_cast<const uint8_t *>(capset_);
    }

  private:
    static constexpr unsigned kCaptureSources = 4;
    VirtioTransport transport_;
    struct CaptureSpares
    {
        VirtioResource *slots[4];
    };

    VirtioResource *resources_{};
    CaptureSpares  *capture_spares_{};
    VirtioResource *desktop_spare_{};
    bool            capture_reuse_enabled_{};
    uint32_t        capture_sources_[kCaptureSources]{};
    void           *capset_{};
    // Both VirGL capsets use the existing VirGL context type. Keep their
    // actual host bounds separately; userspace may request a newer/shorter
    // growable payload than the compositor's cached capset-1 structure.
    struct CapsetBounds
    {
        uint32_t version, bytes;
    } capset_bounds_[2]{};
    uint32_t        capset_bytes_{}, next_resource_{}, context_{}, contexts_{}, width_{1024}, height_{768}, scanouts_{};
    uint64_t        next_fence_{}, pending_token_{}, pending_fence_{};
    G2DDriverFence  pending_ticket_{};
    bool            healthy_{}, stopped_{true}, startup_display_query_timed_out_{};
    uint64_t        render_generation_{};
    uint64_t        render_retired_generation_{};
    bool            render_online_{};
    uint32_t        next_render_context_{2};
    G2DStatus       rpc(void *request, uint32_t bytes, uint32_t expected, void *response, uint32_t capacity,
                         bool user_command = false);
    G2DStatus       command(void *request, uint32_t bytes, bool user_command = false);
    G2DStatus       finish_start();
    G2DStatus       bind_capture_source(uint32_t resource);
    G2DStatus       detach_capture_source(uint32_t resource);
    void            retire_capture_spares();
    void            retire_spare(VirtioResource *&slot);
    G2DStatus       retire_views(VirtioResource &resource);
    G2DStatus       upload_pixels(VirtioResource *resource, const G2DSurfaceView &host, const G2DRect &rect,
                                  const DisplayPatch *patch);
    G2DStatus       transfer(VirtioResource *resource, const G2DRect &rect, bool to_host);
};
} // namespace gpu
