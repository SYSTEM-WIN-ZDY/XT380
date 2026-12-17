// SPDX-License-Identifier: Apache-2.0
#include <graphics/pointer_capture.h>
#include <graphics/permissions.h>
#include <ps2/mouse.h>
#include <syscall/message_queue.h>
#include <xwindow_control.h>
#include <errno.h>

extern XWM_INFO *xwmii;
extern SHEET_INFO *sht_img;
extern mouse_dec ms_dec;
extern int mouse_x, mouse_y;
extern uint64_t nanoTime();

namespace
{
struct Capture
{
    WINDOWLS *window;
    uint64_t lifetime, source_epoch, fence, channel;
    uint32_t token;
    MsgPrcor callback;
};
Capture capture;
uint32_t next_token;
uint64_t observed_pointer_sequence;

bool published(const Capture &lease)
{
    // Resolve the address in the live list before dereferencing it. Allocator
    // reuse must also match the monotonic window identity and callback.
    return lease.window && xwmii && window_contains(xwmii, lease.window) &&
           lease.window->lifetime_id == lease.lifetime && lease.window->WinMPf == lease.callback;
}

bool focused(WINDOWLS *window)
{
    return window && window->w_sheet && sht_img && sheet_contains(sht_img, window->w_sheet) &&
           window->w_sheet == ms_dec.sht_now && window->type == XWIN_NORMAL && window->wayland_input &&
           window->w_task && window->w_task->parent_group &&
           window->w_task->status != DEATH && window->w_task->status != OUT &&
           window->w_task->parent_group->status != DEATH && window->w_task->parent_group->status != OUT &&
           window->w_sheet->bx < int(sht_img->scrx) && window->w_sheet->by < int(sht_img->scry) &&
           !graphics_permissions_active() && !ms_dec.win_move_lock && !ms_dec.win_resize_lock;
}

bool post(const Capture &lease, uint32_t kind, int32_t x, int32_t y, uint64_t timestamp)
{
    MessageInfoFormat message = {};
    message.WinMpf = lease.callback;
    message.msg_type = xpointer_capture_type(kind, lease.token);
    message.hData = timestamp;
    message.lData = xpointer_capture_pair(x, y);
    return message_post_window(lease.window->w_task, message, lease.channel) == 0;
}

void cancel(uint32_t reason, uint64_t timestamp, bool notify)
{
    if (!capture.window) return;
    const Capture old = capture;
    capture = {};
    mouse_cancel_capture_gestures();
    // Revoke before notification. A full/closed channel cannot leave the
    // desktop captured; the adapter also polls the authoritative lease token.
    sheet_set_cursor_hidden(sht_img, false);
    if (!published(old)) return;
    if (notify)
    {
        old.window->wayland_pointer_buttons = 0;
        old.window->wayland_pointer_focused = false;
        post(old, XPOINTER_CAPTURE_CANCEL, int32_t(reason), 0, timestamp);
    }
}

bool validate()
{
    if (!capture.window) return false;
    if (!published(capture) || !focused(capture.window))
    {
        cancel(XPOINTER_CANCEL_FOCUS, nanoTime(), true);
        return false;
    }
    return true;
}
} // namespace

int64_t graphics_pointer_capabilities()
{
    const auto source = graphics_input_pointer_source();
    return XPOINTER_CAP_INTERFACE | (source.relative ? XPOINTER_CAP_RELATIVE | XPOINTER_CAP_CAPTURE : 0);
}

int64_t graphics_pointer_control(WINDOWLS *window, uint64_t operation, uint64_t token)
{
    WindowLifetimeGuard lifetime;
    validate();
    const auto current_source = graphics_input_pointer_source();
    if (capture.window && capture.source_epoch != current_source.epoch)
        cancel(XPOINTER_CANCEL_DEVICE, nanoTime(), true);
    if (operation == XWINDOW_POINTER_STATUS)
    {
        if (token) return -EINVAL;
        return capture.window == window ? capture.token : 0;
    }
    if (operation == XWINDOW_POINTER_RELEASE)
    {
        if (!token || token > XPOINTER_CAPTURE_TOKEN_MASK) return -EINVAL;
        if (capture.window != window || capture.token != token) return -ESTALE;
        cancel(0, 0, false);
        return 0;
    }
    if (operation != XWINDOW_POINTER_LOCK || token) return -EINVAL;
    if (capture.window) return capture.window == window ? int64_t(capture.token) : -EBUSY;
    if (!focused(window) || !window->WinMPf || !window->wayland_keyboard_focused ||
        !window->wayland_pointer_focused) return -EAGAIN;
    const int64_t x = int64_t(mouse_x) - window->w_sheet->bx - (window_has_server_frame(window) ? 12 : 0);
    const int64_t y = int64_t(mouse_y) - window->w_sheet->by - (window_has_server_frame(window) ? 27 : 0);
    if (x < 0 || y < 0 || uint64_t(x) >= window->width || uint64_t(y) >= window->height ||
        hit_test_sheet(sht_img, mouse_x, mouse_y) != window->w_sheet) return -EAGAIN;
    uint64_t channel = 0;
    if (!message_window_channel_valid(window->w_task, &channel)) return -EPIPE;
    const auto source = graphics_input_pointer_source();
    if (!source.relative) return -EOPNOTSUPP;
    // A syscall must not steal pointer reports already queued for the desktop.
    // Retry after the single consumer has applied them under the lifetime gate.
    if (source.sequence != observed_pointer_sequence) return -EAGAIN;
    if (next_token == uint32_t(XPOINTER_CAPTURE_TOKEN_MASK)) return -EOVERFLOW;
    capture = {window, window->lifetime_id, source.epoch, source.sequence, channel, ++next_token, window->WinMPf};
    mouse_cancel_capture_gestures();
    sheet_set_cursor_hidden(sht_img, true);
    return capture.token;
}

bool graphics_pointer_capture_input(const GraphicsRawInput &event)
{
    WindowLifetimeGuard lifetime;
    if (event.kind != GraphicsRawInputKind::Key) observed_pointer_sequence = event.sequence;
    if (!capture.window) return false;
    const bool report = event.kind == GraphicsRawInputKind::Mouse || event.kind == GraphicsRawInputKind::AbsoluteMouse;
    if (event.kind == GraphicsRawInputKind::Resync || event.kind == GraphicsRawInputKind::MouseResync)
    {
        cancel(XPOINTER_CANCEL_DEVICE, event.timestamp_ns, true);
        return false;
    }
    if (!report) return false;
    if (!validate()) return true; // Do not retarget a report from an abandoned capture.
    // Input queued before LOCK belongs to the old desktop stream, including
    // button transitions. The single consumer still adopts its physical levels.
    if (event.sequence <= capture.fence) return true;
    if (event.kind != GraphicsRawInputKind::Mouse || event.device_epoch != capture.source_epoch)
    {
        cancel(XPOINTER_CANCEL_DEVICE, event.timestamp_ns, true);
        return true;
    }
    if (event.dx < -0x800000 || event.dx > 0x7fffff || event.dy < -0x800000 || event.dy > 0x7fffff ||
        event.wheel < -0x7fffff || event.wheel > 0x7fffff)
    {
        cancel(XPOINTER_CANCEL_RANGE, event.timestamp_ns, true);
        return true;
    }
    WINDOWLS *window = capture.window;
    bool delivered = !(event.dx || event.dy) ||
                     post(capture, XPOINTER_CAPTURE_MOTION, event.dx, event.dy, event.timestamp_ns);
    const uint8_t buttons = (event.source_buttons[0] | event.source_buttons[1]) & 7U;
    const uint8_t changed = window->wayland_pointer_buttons ^ buttons;
    for (unsigned index = 0; delivered && index < 3; ++index)
        if (changed & (1U << index))
            delivered = post(capture, XPOINTER_CAPTURE_BUTTON, 0x110 + index,
                             (buttons & (1U << index)) != 0, event.timestamp_ns);
    window->wayland_pointer_buttons = buttons;
    if (delivered && event.wheel)
        delivered = post(capture, XPOINTER_CAPTURE_AXIS, mouse_transform_wheel_delta(event.wheel), 0,
                         event.timestamp_ns);
    if (!delivered) cancel(XPOINTER_CANCEL_DELIVERY, event.timestamp_ns, true);
    return true;
}

void graphics_pointer_cancel(WINDOWLS *window, uint32_t reason)
{
    WindowLifetimeGuard lifetime;
    if (capture.window == window) cancel(reason, nanoTime(), true);
}

void graphics_pointer_cancel_all(uint32_t reason)
{
    WindowLifetimeGuard lifetime;
    cancel(reason, nanoTime(), true);
}

void graphics_pointer_focus_changing(WINDOWLS *target)
{
    WindowLifetimeGuard lifetime;
    if (capture.window && capture.window != target) cancel(XPOINTER_CANCEL_FOCUS, nanoTime(), true);
}
