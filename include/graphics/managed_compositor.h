#pragma once

#include <graphics/accel2d_queue.h>
#include <graphics/perf.h>

namespace gpu {
struct ManagedCompositorStats
{
    uint64_t frames, batches, gpu_commands, cpu_commands, uploads, unchanged_sources;
    uint64_t copy_groups, blend_groups, split_rectangles, split_copy_pixels, split_blend_pixels;
    uint64_t transparent_rectangles, transparent_pixels;
};

// Product compositor state owned by the permanent graphics worker. The caller
// serializes complete begin/draw/finish scopes, outside all sheet spin locks.
// Inputs are immutable private snapshots during a frame. Views are copied into
// managed storage synchronously; no borrowed pixel address reaches the queue.
class ManagedCompositor {
  public:
    G2DStatus begin(uint32_t width, uint32_t height, bool native_copy_groups = false);
    // A resumable scope never waits for a fence. PENDING means the attempted
    // fill/composite was not recorded, or finish has not published the canvas;
    // retry that same operation after returning to the input/service loop.
    G2DStatus begin_async(uint32_t width, uint32_t height, bool native_copy_groups = false);
    // Explicit device-authoritative scope. No batch or final CPU checkpoint.
    // Unsupported operations/device loss fail this scope instead of CPU replay.
    // Uses fresh output after each successful handoff; a later frame cannot
    // mutate the consumer's retained output. Call finish_gpu, not finish.
    // Match the display's byte order while keeping the entire frame on GPU.
    // An initial color records a full clear and permits a canvas without CPU storage.
    G2DStatus begin_gpu_async(uint32_t width, uint32_t height, uint32_t format = G2D_RGBA8888,
                             const G2DColor *initial_color = nullptr);
    // Recompose only damaged pixels into an already retained GPU-authoritative
    // scene. The caller must serialize against presentation and retain its own
    // scene reference until this frame is presented or explicitly invalidated.
    G2DStatus begin_gpu_target_async(uint32_t width, uint32_t height, uint32_t format, G2DSurface *target);
    // The next damaged region may reuse the caller's scratch addresses.
    // Keep the earlier commands and pin their managed inputs until submission.
    void next_source_capture();
    G2DStatus fill(const G2DRect &rect, G2DColor color);
    G2DStatus composite(int32_t x, int32_t y, const G2DSurfaceView &source, const G2DRect &rect, uint32_t mode);
    // Retained managed source, including immutable GPU captures. Records no
    // CPU scan/upload of its pixels; the queue owns it after submission.
    // Input-pool pressure drains a batch and returns PENDING while it retires,
    // rather than limiting the number of retained layers in the whole frame.
    G2DStatus composite_surface(int32_t x, int32_t y, G2DSurface *source, const G2DRect &rect, uint32_t mode);
    // Opaque window content ignores source alpha, including premultiplied
    // Wayland images over black. Copies RGB without CPU pixel inspection.
    G2DStatus copy_surface(int32_t x, int32_t y, G2DSurface *source, const G2DRect &rect, bool force_opaque = false);
    // A recorded sheet-mask operation may have marked pixels for Peek resolve.
    bool peek_mask_recorded() const { return peek_mask_recorded_; }
    // Copies only damage back to the legacy CPU canvas for screenshots/fbdev.
    // The managed output and unchanged source versions remain reusable on GPU.
    G2DStatus finish(G2DSurfaceView &canvas, const G2DRect &damage);
    // PENDING leaves *surface null and is retried without waiting. OK transfers
    // one completed output reference to the caller for g2d_submit_present();
    // release it outside all sheet/dock locks. Error never publishes an output.
    G2DStatus finish_gpu(G2DSurface **surface);
    // Drops only unpublished commands and frame-local lookup keys. Accepted
    // work and its Surface references stay owned by the queue/completion fence.
    void      discard();
    G2DStatus close();
    ManagedCompositorStats stats() const
    {
        return stats_;
    }

  private:
    struct Source
    {
        G2DSurface    *surface;
        const void    *frame_key;
        const void    *previous_key; // Lookup preference only; compare pixels on the first use of a capture.
        G2DSurfaceDesc desc;
        uint64_t       bytes;
        uint64_t       view_stride_bytes; // Borrowed input pitch; desc holds the managed capacity layout.
        uint32_t       view_width, view_height, capture_index;
        bool           opaque, transparent;
    };
    static constexpr uint32_t kSources     = 32;
    static constexpr uint64_t kSourceBytes = 64ULL * 1024 * 1024;
    G2DSurface               *output_{};
    Source                    sources_[kSources]{};
    G2DSurface               *images_[kSources]{};
    uint32_t                  image_count_{};
    G2DCommand                commands_[G2D_MAX_COMMANDS]{};
    G2DFence                 *pending_{};
    GraphicsPerfStamp         pending_performance_{};
    uint64_t                  source_bytes_{};
    uint32_t                  width_{}, height_{}, format_{}, count_{};
    uint32_t                  capture_index_{};
    bool                      active_{}, asynchronous_{}, draining_{}, native_copy_groups_{}, device_only_{};
    bool                      peek_mask_recorded_{};
    G2DStatus                 device_error_{G2D_OK};
    ManagedCompositorStats    stats_{};
    G2DStatus                 begin_format(uint32_t width, uint32_t height, uint32_t format, bool native_copy_groups,
                                         bool device_target);
    G2DStatus                 flush();
    G2DStatus                 retire_completion(bool wait);
    G2DStatus                 source(const G2DSurfaceView &view, Source **result);
    G2DStatus                 append(const G2DCommand &command);
    // Either record the whole expansion, or return PENDING before recording
    // any of it. Retrying one composite must never apply alpha twice.
    G2DStatus                 append_group(const G2DCommand *commands, uint32_t count);
    G2DStatus surface_operation(int32_t x, int32_t y, G2DSurface *source, const G2DRect &rect,
                                uint32_t type, uint32_t mode);
    void                      clear_images();
    void                      clear_sources();
};
} // namespace gpu
