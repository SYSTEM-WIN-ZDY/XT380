#pragma once

#include "virgl_pixel.h"
#include "virtio_gpu.h"
#include <graphics/accel2d_damage.h>
#include <graphics/accel2d_driver3.h>

namespace gpu {
// Product G2D adapter. Unsupported pixel modes stay on the CPU until an exact shader is installed.
class VirglBackend {
  public:
    G2DStatus initialize(const GpuPciDevice &pci);
    // Called by the display owner after unregister, acknowledged reset and
    // retirement of the previous generation's resources. Repeats device self-tests.
    G2DStatus restart();
    bool startup_display_query_timed_out() const
    {
        return device_.startup_display_query_timed_out();
    }
    G2DStatus install();
    G2DStatus install_display();
    // Configure once during display takeover, before registration. No live modesetting yet.
    G2DStatus configure_display(uint32_t width, uint32_t height);
    uint32_t  display_width() const
    {
        return display_width_;
    }
    uint32_t display_height() const
    {
        return display_height_;
    }
    // Total pixels copied by acknowledged partial presentations, across resets.
    uint64_t partial_scanout_pixels() const
    {
        return __atomic_load_n(&partial_scanout_pixels_, __ATOMIC_RELAXED);
    }
    G2DStatus stop();
    bool      healthy() const
    {
        return device_.healthy();
    }

  private:
    VirtioGpu          device_;
    VirglPixelPipeline pixels_;
    VirglPixelPipeline display_pixels_;
    bool               checked_{};
    bool               peek_mask_checked_{};
    VirtioResource    *palette_{};
    VirtioResource    *scratch_[2][2]{};
    VirtioResource    *scanout_[2]{};
    G2DScanoutDamage   scanout_damage_[2]{};
    uint32_t           scanout_slot_{};
    uint32_t           display_width_{}, display_height_{};
    bool               display_installed_{};
    bool               display_checked_{};
    bool               display_partial_reported_{};
    bool               partial_upload_reported_{};
    uint64_t           partial_scanout_pixels_{};
    bool               format_supported(uint32_t format) const;
    G2DStatus          encode(const G2DDriverOperation *operations, uint32_t count, G2DDriverFence ticket);
    G2DStatus          scratch(uint32_t format, uint32_t width, uint32_t height, uint32_t slot = 0);
    G2DStatus          self_test();
    G2DStatus          initialize_renderer();
    G2DStatus          validate_display_copy(VirtioResource &source, VirtioResource &back);
    static G2DStatus   query(void *, const G2DCommand *);
    static G2DStatus   create(void *, const G2DSurfaceDesc *, void **);
    static G2DStatus   capture(void *, const G2DImageSource *, void **);
    static void        release(void *, void *);
    static G2DStatus   upload(void *, void *, const G2DSurfaceView *);
    static G2DStatus   upload_region(void *, void *, const G2DSurfaceView *, const G2DRect *);
    static G2DStatus   upload_regions(void *, void *, const G2DSurfaceView *, const G2DRect *, uint32_t);
    static G2DStatus   download(void *, void *, const G2DRect *, G2DSurfaceView *);
    static G2DStatus   submit(void *, const G2DDriverOperation *, G2DDriverFence);
    static G2DStatus   batch(void *, const G2DDriverOperation *, uint32_t, G2DDriverFence);
    static G2DStatus   poll(void *, G2DDriverFence);
    static G2DStatus   quiesce(void *);
    static G2DStatus   present(void *, void *, const G2DSurfaceDesc *);
    static G2DStatus   present_damage(void *, void *, const G2DSurfaceDesc *, const G2DRect *);
    static G2DStatus   present_regions(void *, void *, const G2DSurfaceDesc *, const G2DRect *, uint32_t);
};
} // namespace gpu
