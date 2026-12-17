#pragma once

#include <efi/fbc.h>
#include <graphics/frame_timing.h>
#include <graphics/accel2d.h>
#include <graphics/cursor_observation.h>
#include <stdint.h>

// Boot-lifetime CPU mirror-copy work, separate from G2DDeviceStats uploads and
// downloads. Fields are sampled independently; this is an approximate snapshot.
struct GraphicsGpuPresentStats
{
    uint64_t full_copies, partial_copies, copied_bytes, copy_time_ns;
    uint64_t queued_presents, copy_failures, map_failures, present_failures, damage_fallbacks;
};

enum class GraphicsGpuComposedSceneState : uint8_t
{
    Unavailable,
    Ready,
    Busy
};

// Only the permanent product graphics worker owns the managed compositor and
// display service. App-triggered forced refreshes keep the synchronous path.
bool graphics_gpu_is_worker();
// Single input owner; startup and desktop use the same ordered FIFO.
bool graphics_gpu_is_input_worker();
// Only the display worker can inspect the active renderer during recovery.
bool graphics_gpu_virgl_active();
// Small VMware damage avoids the upload/render/readback cost of GPU composition;
// native presentation and managed composition of larger regions remain available.
bool graphics_gpu_prefer_cpu_compose(uint64_t pixels);
// Native Gen9 preserves BCS groups around exact alpha work in the compositor.
bool graphics_gpu_prefer_copy_groups();
// The new native backends can resolve the Peek coverage mask on the device.
bool graphics_gpu_peek_mask_enabled();
// NVIDIA Open enables cropped first Paint and deferred multi-batch Paint after display registration.
bool graphics_gpu_nvidia_paint_enabled();
// The new hardware backends enable device-owned live windows after display registration.
bool graphics_gpu_live_paint_enabled();
void graphics_gpu_initialize(const FrameBufferConfig &framebuffer);
void graphics_gpu_service(bool full_desktop_scene_pending = false);
// Input-owner-only pointer update, independent of scene CPU/GPU continuations.
void graphics_gpu_cursor_update();
// Read only on the input owner, immediately after the update above.
GraphicsCursorObservation graphics_gpu_cursor_observation();
void graphics_gpu_frame_started(uint64_t now);
// Worker-only metadata handoff after all frame regions have been published.
// The display service logs completion after the corresponding present retires.
void graphics_gpu_frame_ready(const gpu::FrameTime &frame);
bool graphics_gpu_present_stats(GraphicsGpuPresentStats *stats);
bool     graphics_gpu_can_present_composed();
// Reserve publication of a retained live-Paint scene with region-aware output.
// End a successful reservation by presenting or invalidating the scene.
bool graphics_gpu_begin_composed_update();
// A full native repaint uses independent storage and can render behind an
// accepted present. Defer new side presents until completion or cancellation.
bool graphics_gpu_begin_full_composition();
void graphics_gpu_end_full_composition();
// Worker-only: distinguish a missing/lost scene from a retained scene whose
// present fence still owns the pixels and must retire before local updates.
GraphicsGpuComposedSceneState graphics_gpu_composed_scene_state();
// Worker-only native canvas byte order. An accepted present can still be busy.
uint32_t graphics_gpu_composed_format();
// Keep the completed canvas across BUSY or PENDING, including while an overlay
// merge or a display fence is queued. Only OK confirms the frame's publication.
G2DStatus graphics_gpu_present_composed(G2DSurface *surface, const G2DRect *damage = nullptr, uint32_t count = 1);
// Retain the current GPU-authoritative desktop scene for damage-scoped drawing.
G2DSurface *graphics_gpu_retain_composed_scene();
// Abandon a scene after a partial device frame fails; the next visible frame
// must be rebuilt completely from independent sheet storage.
void graphics_gpu_invalidate_composed_scene();
// Hiding the debug overlay can reveal a retained GPU scene directly. A true
// result queues that worker-owned restoration without copying stale CPU pages.
bool graphics_gpu_restore_composed_scene();
