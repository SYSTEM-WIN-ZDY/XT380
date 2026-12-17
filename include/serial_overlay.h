#pragma once

#include <efi/fbc.h>

struct SerialOverlayRect
{
    int x1;
    int y1;
    int x2;
    int y2;
};

struct SerialOverlayFrame
{
    SerialOverlayRect bounds;
    const uint8_t *pixels;
    uint32_t stride_bytes;
};

/* Product-owned development serial output overlay. Redraw calls only mark
 * damage; show_now is the IRQ-enabled graphics-worker service point. */
extern "C" void serial_overlay_init(const FrameBufferConfig &fbc);
extern "C" void serial_overlay_redraw();
extern "C" void serial_overlay_redraw_part(int x1, int y1, int x2, int y2);
extern "C" void serial_overlay_show_now();
extern "C" void serial_output_observer(const char *text);
// Permanent graphics worker only, between renders. Immutable target and pixel
// storage must remain alive until shutdown. Does not allocate, render or wait.
extern "C" bool serial_overlay_set_target(const FrameBufferConfig *target);
// Use target's geometry and pixel order, but keep its pixels free of panel content.
extern "C" bool serial_overlay_set_buffered_target(const FrameBufferConfig *target);
extern "C" uint64_t serial_overlay_present_generation();
// Graphics-worker snapshot of the last painted, currently visible rectangle.
// Pixels outside it are not overlay content and may have a different GPU owner.
extern "C" bool serial_overlay_present_bounds(SerialOverlayRect *bounds);
// Only for the graphics worker. Borrow pixels until its next render or target change.
extern "C" bool serial_overlay_present_frame(SerialOverlayFrame *frame);

/* IRQ-safe request; false means the development overlay is not enabled. */
extern "C" bool serial_overlay_request_toggle();
/* Graphics worker only, before show_now. Returns a restore rectangle only
 * when hiding a directly painted panel. Buffered output handles its own damage. */
extern "C" bool serial_overlay_service_visibility(SerialOverlayRect *restore);
