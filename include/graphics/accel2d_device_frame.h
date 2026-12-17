// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <graphics/accel2d_queue.h>

#ifdef __cplusplus
extern "C" {
#endif

// Create a packed target with no initial pixels or CPU allocation. Before use
// as a source, readback or display surface, a device frame must replace every
// pixel before reading the target. CPU maps require a completed readback.
G2DStatus g2d_surface_create_device_target(const G2DSurfaceDesc *desc, G2DSurface **surface);

// Validate an operation before recording it. A destination without pixels
// supplies only its layout. Borrowed source pixels still have to be readable.
G2DStatus g2d_query_recording(const G2DOperation *operation);

// Opt-in device-authoritative frame. Uses the existing FIFO, reservations and
// driver owner; it never downloads written surfaces or replays them on CPU.
// All operations must be supported by the current native-batch driver. The
// FIFO admission binds to that device generation while earlier work executes.
// Replacing the driver makes a queued frame fail before touching the new device.
// Valid commands clipped to an empty region complete without reserving surfaces
// or adding device commands. Fully clipped frames still observe FIFO dependencies.
// Cancellation is effective only before execution. After device acceptance,
// destination CPU maps return BUSY until an explicit g2d_readback_image().
// Loss/timeout is reported only after successful quiesce; failed quiesce keeps
// the fence and resources pinned. Lost GPU-only pixels cannot be CPU-replayed.
// Callers must not publish a frame until its completion fence reports OK.
G2DStatus g2d_submit_device_frame(const G2DCommand *commands, uint32_t count, G2DFence *const *dependencies,
                                  uint32_t dependency_count, G2DFence **completion);

// Optional timing for a successful device frame. The device interval ends
// when the executor observes the fence; it includes device polling latency.
typedef struct G2DDeviceFrameTiming
{
    uint64_t queue_ns, prepare_ns, device_observed_ns, publish_ns, consumer_ns;
} G2DDeviceFrameTiming;

G2DStatus g2d_submit_device_frame_timed(const G2DCommand *commands, uint32_t count, G2DFence *const *dependencies,
                                       uint32_t dependency_count, G2DFence **completion);
// Retain the fence through this call. While pending, returns PENDING without
// reading the sample. Failures, untimed submissions and fully clipped frames
// have no device timing sample.
G2DStatus g2d_device_frame_timing(const G2DFence *fence, G2DDeviceFrameTiming *timing);

#ifdef __cplusplus
}
#endif
