// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <graphics/accel2d.h>

struct SHEET;
struct WINDOWLS;
struct GfxRetainedImage;

struct WindowGpuLayer
{
    GfxRetainedImage *image;
    G2DRect           source;
    int32_t           x, y;                   // Destination relative to the sheet, including server borders.
    bool              preserve_alpha = false; // Native paint replaces CPU pixels and keeps legacy sheet blending.
    bool              recover_on_loss = false; // A native desktop may retire an irrecoverably lost paint image.
};

// Metadata-only operations under the existing sheet manager lock. Snapshot
// returns an independent image reference. Detach transfers the registry's
// reference; the caller releases it after unlocking, in ordinary task context.
bool                  window_gpu_snapshot_locked(const SHEET *sheet, WindowGpuLayer *layer);
const WindowGpuLayer *window_gpu_layer_locked(const SHEET *sheet);
GfxRetainedImage     *window_gpu_detach_locked(const SHEET *sheet);
void                  window_gpu_release_layer(WindowGpuLayer *layer);
// Publish a completed native paint image. Retains the new immutable image and
// transfers the old reference through retired, for release after unlocking.
// On failure neither the registry nor the sheet generation changes.
bool window_gpu_publish_paint_locked(SHEET *sheet, const WindowGpuLayer &layer, GfxRetainedImage **retired);

// The caller pins the layer. A recoverable layer reports permanent loss as
// G2D_IMAGE_LOST so callers can distinguish it from a failed transfer.
G2DStatus window_gpu_readback(const WindowGpuLayer &layer);
// Call only after G2D_IMAGE_LOST. Clears the lost portion of a live sheet if
// the same image is still registered, and allows the next native repaint.
void window_gpu_retire_lost(const WindowGpuLayer &layer);

// Rebind an existing, current image to a replacement sheet buffer. Called in
// the resize commit after advancing buffer_generation. Returns the transferred
// reference when the new client clips the entire image. Release it after unlocking.
GfxRetainedImage *window_gpu_resize_locked(const SHEET *sheet, uint64_t old_generation, uint32_t width,
                                          uint32_t height, int32_t x, int32_t y);

// Explicit, lazy recovery for CPU drawing/readback. Pins the window
// lifetime, performs GPU work without spin locks, then publishes CPU pixels.
// A bounded CPU write may leave a disjoint native paint image in place.
int     window_gpu_materialize(WINDOWLS *window, const G2DRect *writes = nullptr, uint32_t write_count = 0);
int     window_gpu_materialize_sheet(SHEET *sheet);

// Owns the CPU portion of a clipped read and pins its immutable GPU image.
// Capture with the sheet lifetime held. Finish the read after releasing it.
struct WindowReadSnapshot
{
    void          *pixels = nullptr;
    WindowGpuLayer layer{};
    G2DRect        area{}, overlap{};

    WindowReadSnapshot() = default;
    ~WindowReadSnapshot();
    WindowReadSnapshot(const WindowReadSnapshot &) = delete;
    WindowReadSnapshot &operator=(const WindowReadSnapshot &) = delete;
};

// Success with pixels == nullptr means the requested rectangle is CPU-backed.
bool window_snapshot_gpu_pixels(const SHEET *sheet, const G2DRect &area, WindowReadSnapshot &snapshot);
int  window_read_pixels(WindowReadSnapshot &snapshot, uint64_t address, bool alpha);

int64_t window_gpu_control(uint64_t operation, uint64_t address);
