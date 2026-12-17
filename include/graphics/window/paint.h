#pragma once

#include <syscall/pxapi.h>
#include <xpaint.h>
#include <graphics/accel2d.h>

struct WindowPaintCall
{
    void *state;
    bool valid;

    WindowPaintCall(uint64_t syscall, uint64_t handle);
    ~WindowPaintCall();
};

bool window_paint_is_handle(uint64_t handle);
WINDOW_HANDLE *window_paint_resolve(uint64_t handle);
// Fills and image copies may defer pixels in the owning transaction. Other
// consumers use resolve(), which completes older commands before CPU access.
WINDOW_HANDLE *window_paint_resolve_deferred(uint64_t handle);
bool window_paint_fills(WINDOW_HANDLE *handle, const G2DRect *rects, uint32_t count, G2DColor color);
bool window_paint_image(SHEET *sheet, int32_t x, int32_t y, const G2DSurfaceView &source,
                        const G2DRect &rect, uint32_t type, uint32_t mode);
bool window_paint_composite_layers(SHEET *sheet, int32_t x, int32_t y, const G2DSurfaceView *layers, uint32_t count);
enum class WindowDrawResult { Fallback, Published, Stale };
// Live draws run with the window lifetime gate held. A stale result means the
// target could not be pinned again after the device wait and cannot be used.
bool window_paint_accepts_live_bitmap(WINDOW_HANDLE *handle, const G2DRect &area);
WindowDrawResult window_paint_live_draw(WINDOW_HANDLE *handle, const G2DOperation *ops, uint32_t count);
bool window_paint_flush(WINDOW_HANDLE *handle);
bool window_paint_refresh(WINDOW_HANDLE *handle, int x1, int y1, int x2, int y2);
int64_t window_paint_control(uint64_t operation, uint64_t handle, uint64_t first, uint64_t second);
void window_paint_forget_window(WINDOWLS *window);
// Drop ordinary/explicit Paint spare storage after a resize, CPU materialization or close.
// The caller must be outside the sheet metadata lock.
void window_paint_drop_live_spare(const SHEET *sheet);
// Reset automatic admission after permanent loss. Holds the window lifetime gate.
void window_paint_rearm_live(const SHEET *sheet);
void window_paint_process_exit(pcb_t process);
void window_paint_note_control_change(SHEET *sheet);
bool window_paint_manages_controls(SHEET *sheet);
bool window_paint_render_control(SHEET *sheet, int x, int y, int width, int height,
                                 void (*render)(SHEET *, void *), void *context);
