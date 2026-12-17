// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <fs/vfs/vfs.h>
#include <graphics/accel2d_image.h>
#include <graphics/render_capture_abi.h>

// Caller pins an actual PRIME vnode for the entire blocking call. This is a
// kernel interface; users cannot supply GPU resource IDs or device pointers.
G2DStatus gfx_prime_capture(vfs_node_t node, uint32_t flags, G2DSurface **surface);

struct GfxCapturedImage;

#ifdef __cplusplus
extern "C" {
#endif

// The caller pins the FD/vnode through acquire. Success returns an independent
// reference, including the image's allocation charge; it outlives that FD.
// Acquire/retain are bounded metadata operations. Release is task-context work
// outside all sheet/dock spin locks. The surface accessor borrows from the image.
int         gfx_captured_image_acquire(vfs_node_t node, GfxCapturedImage **image);
// Native consumers may use the numeric FD helper; it pins the original open
// description inside the core kernel before resolving the capture vnode.
int         gfx_captured_image_acquire_fd(int fd, GfxCapturedImage **image);
// Wrap a completed, kernel-owned surface without copying or reading it back.
// Success retains the surface and charges the same shared capture quota. The
// producer must stop writing it before publication; subsequent frames need a
// distinct surface while a window or compositor can retain this image.
G2DStatus   gfx_captured_image_from_surface(G2DSurface *surface, GfxCapturedImage **image);
void        gfx_captured_image_retain(GfxCapturedImage *image);
void        gfx_captured_image_release(GfxCapturedImage *image);
G2DSurface *gfx_captured_image_surface(const GfxCapturedImage *image);
// Only for an unpublished, privately owned image. A true result permits
// reusing its backing for the next frame while the caller keeps it private.
// Does not wait for outstanding readers or the device worker.
bool        gfx_captured_image_can_recycle(const GfxCapturedImage *image);

#ifdef __cplusplus
}
#endif
