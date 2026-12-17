// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <graphics/accel2d.h>

struct GfxRetainedImage;

extern "C" {

// Retain a completed surface and charge its backing storage until the final
// window/snapshot reference retires. The producer must no longer write it.
G2DStatus gfx_retained_image_from_surface(G2DSurface *surface, GfxRetainedImage **image);
// A retain or accessor is safe under a metadata lock. Release may destroy the
// surface and must run in ordinary task context outside spin locks.
void gfx_retained_image_retain(GfxRetainedImage *image);
void gfx_retained_image_release(GfxRetainedImage *image);
G2DSurface *gfx_retained_image_surface(const GfxRetainedImage *image);
// Call only for a privately owned, retired image after removing it from every
// publication lookup. A true result lets that owner write the surface again.
bool gfx_retained_image_can_recycle(const GfxRetainedImage *image);

}
