// SPDX-License-Identifier: Apache-2.0
// Real capture controller, raw queue and wire decoder. Only native geometry,
// cursor publication and the asynchronous application channel are adapters.
#include <graphics/pointer_capture.h>
#include <cerrno>
#include <climits>
#include <cstdio>

static Process process{};
static Task task{0, &process};
static SHEET sheet{40, 50}, foreign_sheet{400, 50};
static WINDOWLS window{&sheet, &task, nullptr, 1, 320, 240, nullptr, XWIN_NORMAL, true, true, true, true, 0};
static XWM_INFO manager{&window};
static SHEET_INFO screen{1280, 720};
XWM_INFO *xwmii = &manager;
SHEET_INFO *sht_img = &screen;
mouse_dec ms_dec{&sheet, false, false};
int mouse_x = 360 - 1, mouse_y = 290 - 1;
unsigned lifetime_depth;
static bool permission, cursor_hidden, channel_valid = true;
static uint64_t channel_id = 17, now = 1000000000ULL;
static int fail_post = -1, wheel_direction = 1;
static unsigned hide_calls, show_calls;
static std::vector<MessageInfoFormat> messages;
static SHEET *hit = &sheet;

uint64_t nanoTime() { assert(test_irqs_enabled && !test_spin_depth); return now; }
uint64_t graphics_cadence_policy_identity() { return 0; }
bool window_contains(XWM_INFO *m, WINDOWLS *window)
{
    for (auto *entry = m->start; entry; entry = entry->next) if (entry == window) return true;
    return false;
}
bool sheet_contains(SHEET_INFO *, SHEET *s) { return s == &sheet || s == &foreign_sheet; }
SHEET *hit_test_sheet(SHEET_INFO *, int, int) { return hit; }
bool graphics_permissions_active() { assert(!test_spin_depth); return permission; }
void sheet_set_cursor_hidden(SHEET_INFO *, bool hidden)
{
    assert(lifetime_depth && !test_spin_depth && test_irqs_enabled);
    cursor_hidden = hidden;
    if (hidden) ++hide_calls; else ++show_calls;
}
bool message_window_channel_valid(Task *t, uint64_t *channel)
{
    assert(lifetime_depth && !test_spin_depth && t == &task);
    if (channel_valid) *channel = channel_id;
    return channel_valid;
}
int message_post_window(Task *t, const MessageInfoFormat &message, uint64_t channel)
{
    assert(lifetime_depth && !test_spin_depth && test_irqs_enabled && t == &task);
    if (channel != channel_id || !channel_valid) return -EPIPE;
    if (fail_post == 0) return -ENOBUFS;
    if (fail_post > 0) --fail_post;
    messages.push_back(message);
    return 0;
}
extern "C" int mouse_transform_wheel_delta(int wheel) { return wheel * wheel_direction; }
void mouse_cancel_capture_gestures() { assert(lifetime_depth && !test_spin_depth && test_irqs_enabled); }
static void callback(uint64_t, uint64_t, uint64_t) {}
static void other_callback(uint64_t, uint64_t, uint64_t) {}

static GraphicsRawInput pop()
{
    GraphicsRawInput event{};
    assert(graphics_input_pop(&event) && !test_spin_depth && test_irqs_enabled);
    return event;
}

static GraphicsRawInput report(int x, int y, uint8_t buttons = 0, int wheel = 0, uint8_t source = 0)
{
    graphics_input_publish_mouse(x, y, buttons, wheel, source, uint64_t(&sheet));
    return pop();
}

static uint32_t lock()
{
    const int64_t token = graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0);
    assert(token > 0 && uint64_t(token) <= XPOINTER_CAPTURE_TOKEN_MASK && cursor_hidden);
    return uint32_t(token);
}

static XPointerCaptureEvent message(unsigned index, uint32_t kind, uint32_t token)
{
    assert(index < messages.size());
    XPointerCaptureEvent event{};
    const auto &value = messages[index];
    assert(value.WinMpf == callback && xpointer_decode_capture(value.msg_type, value.hData, value.lData, &event));
    assert(event.kind == kind && event.token == token);
    return event;
}

static void fresh()
{
    graphics_pointer_cancel_all(XPOINTER_CANCEL_WINDOW);
    window = {&sheet, &task, nullptr, window.lifetime_id + 1, 320, 240, callback,
              XWIN_NORMAL, true, true, true, true, 0};
    sheet = {40, 50};
    process.status = task.status = 0;
    manager.start = &window;
    ms_dec = {&sheet, false, false};
    hit = &sheet;
    mouse_x = 359; mouse_y = 289;
    permission = false; channel_valid = true; fail_post = -1; wheel_direction = 1;
    graphics_input_reset();
    assert(!graphics_pointer_capture_input(pop()));
    assert(!graphics_pointer_capture_input(report(0, 0)));
    messages.clear();
    hide_calls = show_calls = 0;
}

static void source_query_and_grant_fence()
{
    window.WinMPf = callback;
    assert(graphics_pointer_capabilities() == XPOINTER_CAP_INTERFACE);
    fresh();
    assert(graphics_pointer_capabilities() == 7);
    graphics_input_publish_absolute_mouse(100, 100, 0, 0, 0);
    assert(graphics_pointer_capabilities() == XPOINTER_CAP_INTERFACE);
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == -EOPNOTSUPP);
    assert(!graphics_pointer_capture_input(pop()));
    auto queued = report(1, 2);
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == -EAGAIN && !cursor_hidden);
    assert(!graphics_pointer_capture_input(queued));
    uint32_t token = lock();
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == token);
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_STATUS, 0) == token);
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_RELEASE, token + 1) == -ESTALE && cursor_hidden);
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_RELEASE, token) == 0 && !cursor_hidden);
    assert(messages.empty() && hide_calls == 1 && show_calls == 1);
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_RELEASE, token) == -ESTALE);
}

static void focus_ownership_and_geometry()
{
    fresh();
    permission = true;
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == -EAGAIN);
    permission = false;
    ms_dec.sht_now = &foreign_sheet;
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == -EAGAIN);
    ms_dec.sht_now = &sheet;
    window.wayland_keyboard_focused = false;
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == -EAGAIN);
    window.wayland_keyboard_focused = true;
    window.wayland_pointer_focused = false;
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == -EAGAIN);
    window.wayland_pointer_focused = true;
    hit = &foreign_sheet;
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == -EAGAIN);
    hit = &sheet;
    mouse_x = 360;
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == -EAGAIN);
    mouse_x = 359;
    window.client_decorated = false;
    mouse_x = 41;
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == -EAGAIN);
    mouse_x = 60; mouse_y = 90;
    channel_valid = false;
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == -EPIPE);
    channel_valid = true;
    task.status = DEATH;
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_LOCK, 0) == -EAGAIN);
    task.status = 0;
    lock();
    graphics_pointer_focus_changing(&window);
    assert(cursor_hidden);
    graphics_pointer_focus_changing(nullptr);
    assert(!cursor_hidden && messages.size() == 1 && !window.wayland_pointer_focused);
}

static void unclipped_motion_edges_and_timestamps()
{
    fresh();
    uint32_t token = lock();
    int64_t dx = 0, dy = 0;
    now = 0x1234567800000000ULL;
    for (unsigned index = 0; index < 24; ++index)
    {
        assert(graphics_pointer_capture_input(report(64, -20)));
        auto input = message(index, XPOINTER_CAPTURE_MOTION, token);
        dx += input.x; dy += input.y;
        assert(input.timestamp_ns == now && mouse_x == 359 && mouse_y == 289 && cursor_hidden);
        now += 1000000;
    }
    assert(dx == 1536 && dy == -480);
    // Raw displacement survives even at the desktop edge. The capture path
    // never applies the desktop pointer-speed setting or manufactures a warp.
    assert(graphics_pointer_capture_input(report(-8192, 2048, 1, -2)));
    assert(message(24, XPOINTER_CAPTURE_MOTION, token).x == -8192);
    assert(message(25, XPOINTER_CAPTURE_BUTTON, token).x == 0x110);
    assert(message(25, XPOINTER_CAPTURE_BUTTON, token).y == 1);
    assert(message(26, XPOINTER_CAPTURE_AXIS, token).x == -2);
    wheel_direction = -1;
    assert(graphics_pointer_capture_input(report(0, 0, 0, 3)));
    assert(message(27, XPOINTER_CAPTURE_BUTTON, token).y == 0);
    assert(message(28, XPOINTER_CAPTURE_AXIS, token).x == -3);
    graphics_pointer_cancel_all(XPOINTER_CANCEL_FOCUS);
    assert(message(29, XPOINTER_CAPTURE_CANCEL, token).x == XPOINTER_CANCEL_FOCUS && !cursor_hidden);
}

static void device_barrier_lifetime_and_channel_failures()
{
    fresh();
    uint32_t token = lock();
    graphics_input_resync_mouse_source(0);
    assert(!graphics_pointer_capture_input(pop()) && !cursor_hidden);
    assert(message(0, XPOINTER_CAPTURE_CANCEL, token).x == XPOINTER_CANCEL_DEVICE);
    assert(graphics_pointer_capabilities() == XPOINTER_CAP_INTERFACE);

    fresh(); token = lock();
    auto old = report(19, -7);
    graphics_pointer_cancel(&window, XPOINTER_CANCEL_WINDOW);
    assert(!graphics_pointer_capture_input(old));
    window.wayland_pointer_focused = true;
    uint32_t replacement = lock();
    assert(replacement > token && graphics_pointer_capture_input(old));
    assert(messages.size() == 1); // Old report cannot acquire the new lease token.

    fresh(); token = lock();
    graphics_input_publish_absolute_mouse(1279, 719, 0, 0, 0);
    assert(graphics_pointer_capture_input(pop()) && !cursor_hidden);
    assert(message(0, XPOINTER_CAPTURE_CANCEL, token).x == XPOINTER_CANCEL_DEVICE);

    fresh(); token = lock();
    assert(graphics_pointer_capture_input(report(1, 1, 0, 0, 1)) && !cursor_hidden);
    assert(message(0, XPOINTER_CAPTURE_CANCEL, token).x == XPOINTER_CANCEL_DEVICE);

    fresh(); token = lock();
    // A full application queue can lose the cancellation too; STATUS must
    // still revoke and restore the cursor, rather than depend on notification.
    fail_post = 0;
    assert(graphics_pointer_capture_input(report(1, 2, 1)) && !cursor_hidden && messages.empty());
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_STATUS, 0) == 0);

    fresh(); token = lock();
    fail_post = 1;
    assert(graphics_pointer_capture_input(report(1, 2, 1)) && !cursor_hidden && messages.size() == 1);
    assert(message(0, XPOINTER_CAPTURE_MOTION, token).x == 1);
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_STATUS, 0) == 0);

    fresh(); token = lock();
    graphics_input_resync_mouse_source(0);
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_STATUS, 0) == 0 && !cursor_hidden);
    assert(message(0, XPOINTER_CAPTURE_CANCEL, token).x == XPOINTER_CANCEL_DEVICE);
    assert(!graphics_pointer_capture_input(pop()));

    fresh(); token = lock();
    for (unsigned i = 0; i < 1024; ++i) graphics_input_publish_key({22, i, uint64_t(&sheet), 0, 30});
    graphics_input_publish_mouse(1, 2, 1, 0, 0, uint64_t(&sheet));
    const auto barrier = pop();
    assert(barrier.kind == GraphicsRawInputKind::Resync);
    assert(!graphics_pointer_capture_input(barrier) && !cursor_hidden);
    assert(message(0, XPOINTER_CAPTURE_CANCEL, token).x == XPOINTER_CANCEL_DEVICE);

    fresh(); token = lock();
    ++channel_id;
    assert(graphics_pointer_capture_input(report(1, 2)) && !cursor_hidden && messages.empty());

    fresh(); token = lock();
    ++window.lifetime_id;
    assert(graphics_pointer_capture_input(report(1, 2)) && !cursor_hidden && messages.empty());

    fresh(); token = lock();
    window.WinMPf = other_callback;
    assert(graphics_pointer_capture_input(report(1, 2)) && !cursor_hidden && messages.empty());

    fresh(); token = lock();
    manager.start = nullptr;
    graphics_pointer_cancel(&window, XPOINTER_CANCEL_WINDOW);
    assert(!cursor_hidden && messages.empty());
    manager.start = &window;
}

static void overflow_and_invalid_wire()
{
    fresh();
    uint32_t token = lock();
    assert(graphics_pointer_capture_input(report(INT_MAX, INT_MIN)) && !cursor_hidden);
    assert(message(0, XPOINTER_CAPTURE_CANCEL, token).x == XPOINTER_CANCEL_RANGE);
    fresh(); token = lock();
    assert(graphics_pointer_capture_input(report(-0x800000, 0x7fffff)));
    assert(message(0, XPOINTER_CAPTURE_MOTION, token).x == -0x800000);
    assert(message(0, XPOINTER_CAPTURE_MOTION, token).y == 0x7fffff);
    XPointerCaptureEvent event{};
    const auto type = xpointer_capture_type(XPOINTER_CAPTURE_MOTION, UINT32_MAX);
    assert(xpointer_decode_capture(type, UINT64_MAX, xpointer_capture_pair(INT_MIN, INT_MAX), &event));
    assert(event.token == UINT32_MAX && event.timestamp_ns == UINT64_MAX && event.x == INT_MIN && event.y == INT_MAX);
    assert(!xpointer_decode_capture(type | (1ULL << 63), 0, 0, &event));
    assert(!xpointer_decode_capture(type | (1ULL << 51), 0, 0, &event));
    assert(!xpointer_decode_capture(xpointer_capture_type(XPOINTER_CAPTURE_MOTION, 0), 0, 0, &event));
    assert(!xpointer_decode_capture(type, 0, 0, nullptr));
    graphics_pointer_cancel_all(XPOINTER_CANCEL_WINDOW);
}

static void discarded_motion_does_not_hold_the_grant_fence()
{
    fresh();
    for (unsigned index = 0; index < 960; ++index)
        graphics_input_publish_mouse(1, 0, 0, 0, 0, 0);
    const auto queued = graphics_input_pointer_source();
    graphics_input_publish_mouse(1, 0, 0, 0, 0, 0); // Reserved capacity drops pure motion.
    const auto discarded = graphics_input_pointer_source();
    assert(graphics_input_take_overflow().motion_dropped == 1);
    assert(discarded.sequence == queued.sequence && discarded.epoch == queued.epoch);
    for (unsigned index = 0; index < 960; ++index) assert(!graphics_pointer_capture_input(pop()));
    // No new report is needed once all published desktop input was consumed.
    const auto token = lock();
    assert(graphics_pointer_control(&window, XWINDOW_POINTER_RELEASE, token) == 0);
}

int main()
{
    source_query_and_grant_fence();
    focus_ownership_and_geometry();
    unclipped_motion_edges_and_timestamps();
    device_barrier_lifetime_and_channel_failures();
    overflow_and_invalid_wire();
    discarded_motion_does_not_hold_the_grant_fence();
    assert(!cursor_hidden && !lifetime_depth && test_irqs_enabled && !test_spin_depth);
    std::puts("NATIVE_POINTER_CAPTURE_PASS raw_queue=real controller=real wire=real native_backend=adapter");
}
