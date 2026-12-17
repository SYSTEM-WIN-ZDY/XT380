// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <graphics/accel2d_queue.h>

// Product-kernel extension of the existing FIFO. These synchronous callbacks run
// only on its permanent worker, between complete 2D jobs, under the same executor
// gate as driver removal. No callback may return with an unfinished DMA request.
// Context remains owned by the fence until its final release; never borrow user
// memory or a producer's stack. This does not expose driver callbacks to users.
typedef G2DStatus (*G2DExternalCallback)(void *context);
typedef void (*G2DExternalRelease)(void *context);

extern "C" G2DStatus g2d_submit_external(G2DExternalCallback callback, void *context, G2DExternalRelease release,
                                         G2DFence **completion);
