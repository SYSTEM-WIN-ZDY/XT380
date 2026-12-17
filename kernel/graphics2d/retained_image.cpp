// SPDX-License-Identifier: Apache-2.0
#include <graphics/render_capture.h>
#include <graphics/retained_image.h>

// Older graphics modules import these names. Keep their opaque handles on
// the same reference and quota path as new capture clients.
G2DStatus gfx_retained_image_from_surface(G2DSurface *surface, GfxRetainedImage **image)
{
    if (!image) return G2D_INVALID;
    GfxCapturedImage *captured = nullptr;
    const auto status = gfx_captured_image_from_surface(surface, &captured);
    *image = reinterpret_cast<GfxRetainedImage *>(captured);
    return status;
}

void gfx_retained_image_retain(GfxRetainedImage *image)
{
    gfx_captured_image_retain(reinterpret_cast<GfxCapturedImage *>(image));
}

void gfx_retained_image_release(GfxRetainedImage *image)
{
    gfx_captured_image_release(reinterpret_cast<GfxCapturedImage *>(image));
}

G2DSurface *gfx_retained_image_surface(const GfxRetainedImage *image)
{
    return gfx_captured_image_surface(reinterpret_cast<const GfxCapturedImage *>(image));
}

bool gfx_retained_image_can_recycle(const GfxRetainedImage *image)
{
    return gfx_captured_image_can_recycle(reinterpret_cast<const GfxCapturedImage *>(image));
}
