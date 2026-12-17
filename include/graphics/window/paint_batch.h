#pragma once

#include <graphics/accel2d_damage.h>

struct PaintBatch;

struct PaintBatchCompletion
{
    uint32_t fills, blits, composites, device_commands;
    bool seeded, partial;
    uint32_t submissions{};
    uint64_t initialized_pixels{}, overwritten_pixels{};
    uint64_t seed_pixels{};
    bool reused{};
    uint32_t checkpoint_blits{};
    uint32_t wallpaper_blits{};
    uint32_t opaque_wallpaper_blits{};
    // Writes after clipping in a partial frame with an aligned seed. The
    // initialized pixels copied from the previous publication are excluded.
    G2DDamage writes{};
};

struct PaintSurfaceReuse
{
    // A privately owned device surface with matching layout. Its pixels
    // already match the published seed outside difference.
    G2DSurface *target;
    G2DRect difference;
    // Optional tighter coverage inside difference for the deferred batch.
    const G2DDamage *regions{};
};

// Only copied commands and owned managed surfaces reach the worker, never a
// borrowed sheet/user view. A retained seed makes CPU pixels stale until an
// explicit CPU barrier; it must never be replayed from the old sheet buffer.
// Record a primitive's fills together. On failure no part of the new primitive
// is recorded. The caller must check the CPU barrier before drawing directly.
// allow_multiple keeps commands in the transaction beyond one device submission.
bool      paint_batch_fills(PaintBatch **batch, const G2DSurfaceView &target, const G2DRect *rects,
                            uint32_t count, G2DColor color, bool allow_multiple = false);
inline bool paint_batch_fill(PaintBatch **batch, const G2DSurfaceView &target, const G2DRect &rect, G2DColor color,
                             bool allow_multiple = false)
{
    return paint_batch_fills(batch, target, &rect, 1, color, allow_multiple);
}
// Snapshot the clipped source now. No decoder/user pixels are retained by the
// batch, including when the caller immediately changes or releases its view.
// For recurring small bitmaps, retain_source reuses an exactly matching owned
// snapshot across commits so that its uploaded device image can be reused.
bool      paint_batch_image(PaintBatch **batch, const G2DSurfaceView &target, int32_t x, int32_t y,
                            const G2DSurfaceView &source, const G2DRect &rect, uint32_t type, uint32_t mode,
                            bool allow_multiple = false, bool retain_source = false);
// Ordered straight-alpha sources of the same size, already clipped to the
// target. Record the whole group or leave the caller free to replay it.
bool      paint_batch_composite_layers(PaintBatch **batch, const G2DSurfaceView &target, int32_t x, int32_t y,
                                       const G2DSurfaceView *layers, uint32_t count);
bool      paint_batch_seed(PaintBatch **batch, G2DSurface *surface, const G2DRect &client);
// After a resize, only the overlap is authoritative in the old image.
// The private CPU backing supplies the surrounding pixels of the new frame.
bool      paint_batch_seed_resized(PaintBatch **batch, G2DSurface *surface, const G2DRect &source,
                                   const G2DRect &destination);
// On OK transfers an immutable, completed device surface to the caller, with
// no readback. UNSUPPORTED selects the ordinary CPU-checkpoint path. Failure
// does not discard commands: a valid CPU checkpoint can still be replayed.
// Publication clips writes to that rectangle. Without a seed, a caller that
// supplies uploaded_patch may publish just the crop and keep the rest on the
// live CPU sheet. On success uploaded_patch is empty for a full-size surface.
// combine_uploads shares native transfers among compatible bitmap snapshots.
// skip_overwritten_init allows a full publication to initialize just the
// pixels that survive an unconditional first draw.
// reuse allows a partial, aligned publication to repair only the difference.
// The caller must discard the spare on failure; it may have been modified.
G2DStatus paint_batch_complete_device(PaintBatch *batch, const G2DSurfaceView &target, G2DSurface **surface,
                                      const G2DRect *publication = nullptr, PaintBatchCompletion *proof = nullptr,
                                      G2DRect *uploaded_patch = nullptr, bool combine_uploads = false,
                                      bool skip_overwritten_init = false, const PaintSurfaceReuse *reuse = nullptr);
// An ordinary rectangle has at most four disjoint edges. The previous
// publication, when needed, is copied before drawing in the same submission.
inline constexpr uint32_t max_live_paint_ops = 4;
inline G2DRect live_paint_destination(const G2DOperation &op)
{
    return op.type == G2D_OP_FILL ? op.rect : G2DRect{op.dst_x, op.dst_y, op.rect.width, op.rect.height};
}
G2DRect live_paint_overwrite(const G2DOperation &op);
void live_paint_backing_regions(const G2DRect &canvas, const G2DRect &seed, const G2DRect &overwrite,
                                G2DRect (&regions)[4]);
struct LivePaintBacking
{
    G2DSurface *strips[4]{};
};
bool paint_batch_can_start_live(const G2DRect &canvas);
G2DSurface *paint_batch_snapshot_pixels(const G2DSurfaceView &source, const G2DRect &rect);
struct LivePaintCompletion
{
    uint32_t commands, seed_copies;
    uint64_t seed_pixels;
    bool reused;
};

// A placement positions a smaller retained seed in the new canvas. Backing
// strips supply pixels outside it that the first draw does not overwrite.
G2DStatus paint_batch_complete_live(const G2DRect &canvas, G2DSurface *seed, const G2DRect &seed_rect,
                                    const G2DOperation *ops, uint32_t count, G2DSurface **surface,
                                    LivePaintCompletion *proof = nullptr, const PaintSurfaceReuse *reuse = nullptr,
                                    const G2DRect *seed_placement = nullptr, const LivePaintBacking *backing = nullptr);
bool      paint_batch_flush(PaintBatch *batch, const G2DSurfaceView &target);
bool      paint_batch_failed(const PaintBatch *batch);
// Flush the private prefix into a device image and use it as the seed for
// later draws. Returns a separate reference to the immutable prefix.
G2DStatus paint_batch_save_checkpoint(PaintBatch **batch, const G2DSurfaceView &target, const G2DRect &client,
                                      G2DSurface **checkpoint, bool combine_uploads);
enum PaintCheckpointLayer : unsigned
{
    PAINT_CHECKPOINT_SCENE,
    PAINT_CHECKPOINT_WALLPAPER,
    PAINT_CHECKPOINT_COUNT,
};
bool      paint_batch_restore_checkpoint(PaintBatch **batch, const G2DSurfaceView &target, G2DSurface *checkpoint,
                                         const G2DRect &rect, PaintCheckpointLayer layer = PAINT_CHECKPOINT_SCENE,
                                         G2DCopyMode mode = G2D_COPY_RGBA);
void      paint_batch_discard(PaintBatch *batch);
void      paint_batch_destroy(PaintBatch *batch);
