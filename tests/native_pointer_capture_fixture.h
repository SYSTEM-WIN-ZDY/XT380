// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <graphics/raw_input.h>
#include <cpu/lock.h>
#include <xpointer_capture.h>
#include <xwindow_control.h>
#include <cassert>
#include <cstdint>
#include <vector>

enum { XWIN_NORMAL, XWIN_FRAME_OFF, DEATH = 7, OUT = 8 };
using MsgPrcor = void (*)(uint64_t, uint64_t, uint64_t);
struct Process { int status; };
struct Task { int status; Process *parent_group; };
struct SHEET { int bx, by; };
struct WINDOWLS
{
    SHEET *w_sheet;
    Task *w_task;
    WINDOWLS *next;
    uint64_t lifetime_id;
    uint32_t width, height;
    MsgPrcor WinMPf;
    int type;
    bool wayland_input, client_decorated, wayland_keyboard_focused, wayland_pointer_focused;
    uint8_t wayland_pointer_buttons;
};
struct XWM_INFO { WINDOWLS *start; };
struct SHEET_INFO { uint32_t scrx, scry; };
struct mouse_dec { SHEET *sht_now; bool win_move_lock, win_resize_lock; };
struct MessageInfoFormat { MsgPrcor WinMpf; uint64_t msg_type, lData, hData; };
static_assert(sizeof(MessageInfoFormat) == 32);
extern XWM_INFO *xwmii;
extern SHEET_INFO *sht_img;
extern mouse_dec ms_dec;
extern int mouse_x, mouse_y;
extern unsigned lifetime_depth;

struct WindowLifetimeGuard
{
    WindowLifetimeGuard() { assert(test_irqs_enabled && !test_spin_depth); ++lifetime_depth; }
    ~WindowLifetimeGuard() { assert(lifetime_depth && !test_spin_depth); --lifetime_depth; }
};
inline bool window_has_server_frame(const WINDOWLS *window) { return !window->client_decorated; }
bool window_contains(XWM_INFO *manager, WINDOWLS *window);
bool sheet_contains(SHEET_INFO *, SHEET *sheet);
SHEET *hit_test_sheet(SHEET_INFO *, int, int);
bool graphics_permissions_active();
void sheet_set_cursor_hidden(SHEET_INFO *, bool hidden);
int message_post_window(Task *task, const MessageInfoFormat &message, uint64_t channel);
bool message_window_channel_valid(Task *task, uint64_t *channel);
extern "C" int mouse_transform_wheel_delta(int wheel);
void mouse_cancel_capture_gestures();
