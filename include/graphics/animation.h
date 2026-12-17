#pragma once

#include <graphics/window/window.h>
#include <xanimation.h>

// All typed entry points except process_exit/cancel_position/forget_window are
// called with window_lifetime_lock held. The metadata spin lock never spans
// allocation, user copies, notification delivery, or compositor refresh.
XAnimResult graphics_animation_start(pcb_t owner, WINDOWLS *window, const XAnimDesc &description,
                                    XAnimHandle *handle);
XAnimResult graphics_animation_control(pcb_t owner, XAnimHandle handle, XAnimU32 operation);
XAnimResult graphics_animation_query(pcb_t owner, XAnimHandle handle, XAnimSnapshot *snapshot);
void graphics_animation_acknowledge(pcb_t owner, XAnimHandle handle, XAnimU64 sequence);
XAnimResult graphics_animation_release(pcb_t owner, XAnimHandle handle);

void graphics_animation_tick(uint64_t now_ns);
void graphics_animation_cancel_position(SHEET *sheet);
// Called by delete_window before releasing the window's lifetime lock.
void graphics_animation_forget_window(WINDOWLS *window);
void graphics_animation_process_exit(pcb_t owner);

// User-memory boundary; these functions acquire the window lifetime lock.
XAnimResult graphics_animation_start_user(uint64_t description, uint64_t handle);
XAnimResult graphics_animation_control_user(uint64_t handle, uint64_t operation);
XAnimResult graphics_animation_query_user(uint64_t handle, uint64_t snapshot);
XAnimResult graphics_animation_release_user(uint64_t handle);
