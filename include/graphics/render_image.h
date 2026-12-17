// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

// Private XJ380 render-node query, not a Linux/virtio DRM extension claim.
// A supported image is a single-level, single-plane 32-bit texture. Its
// mmap storage is a transfer destination, never a coherent dma-buf mapping.
// When STAGING is set, COPY_TRANSFER3D into a separate staging BO is required;
// otherwise call TRANSFER_FROM_HOST before reading it. Implicit modifier describes
// the GPU object; stride describes its bounded guest transfer layout.
struct GfxRenderImage
{
    uint32_t version, handle;
    uint32_t width, height, stride, format, bytes, flags;
    uint64_t modifier;
};

#define GFX_RENDER_IMAGE_QUERY    0xc028647aU
#define GFX_RENDER_IMAGE_VERSION  1U
#define GFX_RENDER_IMAGE_ARGB8888 0x34325241U
#define GFX_RENDER_IMAGE_ABGR8888 0x34324241U
#define GFX_RENDER_IMAGE_XRGB8888 0x34325258U
#define GFX_RENDER_IMAGE_XBGR8888 0x34324258U
#define GFX_RENDER_IMAGE_IMPLICIT 0x00ffffffffffffffULL

#define GFX_RENDER_IMAGE_STAGING 1U

// Describe a pinned PRIME FD without attaching it to the caller's render
// context. The output describes the source; image.handle must be zero.
#define GFX_RENDER_PRIME_IMAGE_QUERY 0xc030647cU

struct GfxRenderPrimeImage
{
    int32_t        prime_fd;
    uint32_t       reserved;
    struct GfxRenderImage image;
};

#ifdef __cplusplus
static_assert(sizeof(GfxRenderPrimeImage) == 48, "PRIME image query ioctl layout");
#endif
