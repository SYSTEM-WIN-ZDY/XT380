// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

// Product-only native window consumer. An image FD is an immutable private
// capture, never a PRIME resource ID. Success retains it independently of FD
// closure. The source rectangle replaces the complete opaque client area.
#define XAPI_WINDOW_GPU_IMAGE 7511U
#define XWINDOW_GPU_QUERY     0U
#define XWINDOW_GPU_PUBLISH   1U
#define XWINDOW_GPU_READ      2U
#define XWINDOW_GPU_PUBLISH_CLIPPED 3U
#define XWINDOW_GPU_VERSION   1U

// PUBLISH_CLIPPED uses the same version-1 request and source bounds. It crops
// the image to the actual client size under the window lifetime gate, and
// clears any uncovered client area to opaque black. It does not scale or read
// image pixels. PUBLISH retains its original exact-size/-EAGAIN contract.

struct XWindowGpuImage
{
    uint32_t version, flags;
    uint64_t window;
    int32_t image_fd, reserved;
    uint32_t width, height;
    int32_t source_x, source_y;
};

// Explicit fallback only: download this immutable image to packed, top-down
// BGRA bytes. Dimensions are checked against the captured image, not trusted.
struct XWindowGpuRead
{
    uint32_t version, flags;
    int32_t image_fd, reserved;
    uint64_t pixels;
    uint32_t width, height;
};

#ifdef __cplusplus
static_assert(sizeof(XWindowGpuImage) == 40, "Native GPU image request layout");
static_assert(sizeof(XWindowGpuRead) == 32, "Native GPU image readback layout");
#endif
