// XJ380 product adapter for the Apache-2.0 OpenXJ380 Wayland protocol core.
#include <xapi.h>
#include <xguiapi.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>
#include <xime.h>
#include <ime_utf8.h>
#include <xpointer_capture.h>
#include "../../OpenXJ380/user/wayland/server.h"
#include "transport.h"
#include "input_timing.h"
#include "dispatch_budget.h"
#include "software_pixels.h"
#include "../../include/graphics/render_image.h"
#include "../../include/graphics/render_capture_abi.h"
#include "../../include/graphics/window_gpu_abi.h"
#ifdef XJ380_XWAYLAND_ADAPTER
#include "../../OpenXJ380/user/x11/xwm.h"
namespace { xjx11::Manager *x11_manager; }
#endif

namespace
{
using xjwayland::Session;
// A single v2 commit can arrive as 1023 separate ASCII MSG_CHAR callbacks.
constexpr unsigned client_limit = 16, window_limit = 32, event_limit = XIME_COMMIT_BYTES + 256;
struct Vector { void *base; size_t size; };
struct Message
{
    void *name;
    uint32_t name_length;
    Vector *vectors;
    size_t vector_count;
    void *control;
    size_t control_length;
    int flags;
};
struct Control { size_t length; int level, type; };
struct Client
{
    int fd, keymap_fd, peer_pid;
    Session *session;
    native_wayland::OutputQueue output;
    xjwayland::FeedResult pending;
#ifdef XJ380_WAYLAND_INPUT_TIMING
    uint32_t timing_id;
    uint64_t timing_enqueued, timing_sent;
#endif
};
struct NativeWindow
{
    Client *client;
    uint32_t surface;
    HDLE handle;
    int32_t frame_x, frame_y, pointer_x, pointer_y;
    uint8_t keys[96];
    unsigned frame_count;
    bool native_grab;
    unsigned gpu_frames, cpu_frames, capture_reads;
    uint32_t capture_token;
    xjwayland::Decoration decoration;
    unsigned gpu_scale_fallbacks, gpu_geometry_fallbacks, gpu_publish_fallbacks;
    uint32_t text_control;
    uint64_t ime_token;
};
struct NativeEvent { unsigned window; UINT64 type, high, low; };
Client clients[client_limit];
NativeWindow windows[window_limit];
native_wayland::SoftwarePixels software_pixels;
NativeEvent events[event_limit];
unsigned event_read, event_write;
#ifdef XJ380_WAYLAND_INPUT_TIMING
uint64_t event_received_ticks[event_limit];
uint32_t next_timing_client;
#endif
bool event_overflow;
bool native_input_trace;
unsigned native_input_trace_count;
uint8_t *keymap_bytes;
uint32_t keymap_size;
NativeWindow *keyboard_window, *pointer_window;
uint64_t next_ime_token;

int64_t call(uint64_t number, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0,
             uint64_t d = 0, uint64_t e = 0, uint64_t f = 0)
{
    return int64_t(enter_syscall(number, a, b, c, d, e, f));
}

void serial(const char *text) { call(XAPI_OUTPUT_SERIAL, uint64_t(text)); }
void close_fd(void *, int fd) { call(SYS_CLOSE, fd); }

#include "dmabuf.h"

int duplicate_output(void *, int fd)
{
    return int(call(SYS_DUP, fd));
}

int64_t send_output(void *context, const void *bytes, size_t length, int fd)
{
    auto *client = static_cast<Client *>(context);
    Vector vector = {const_cast<void *>(bytes), length};
    alignas(8) uint8_t ancillary[24] = {};
    Message message = {nullptr, 0, &vector, 1, nullptr, 0, 0};
    if (fd >= 0)
    {
        Control header = {sizeof(Control) + sizeof(int), 1, 1};
        memcpy(ancillary, &header, sizeof(header));
        memcpy(ancillary + sizeof(header), &fd, sizeof(fd));
        message.control = ancillary;
        message.control_length = sizeof(ancillary);
    }
#ifdef XJ380_WAYLAND_INPUT_TIMING
    uint64_t started = wayland_timing::ticks();
#endif
    int64_t sent = call(46, client->fd, uint64_t(&message), 0x4040); // DONTWAIT | NOSIGNAL.
#ifdef XJ380_WAYLAND_INPUT_TIMING
    uint64_t first = client->timing_sent;
    if (sent > 0) client->timing_sent += uint64_t(sent);
    wayland_timing::note(wayland_timing::Send, client->timing_id, uint32_t(length), uint32_t(sent),
                         first, client->timing_sent, started);
#endif
    return sent;
}

native_wayland::Transport transport(Client *client)
{
    return {client, duplicate_output, close_fd, send_output};
}

bool emit(void *context, const void *bytes, size_t length)
{
    auto *client = static_cast<Client *>(context);
    bool accepted = client->output.append(transport(client), bytes, length);
#ifdef XJ380_WAYLAND_INPUT_TIMING
    uint64_t first = client->timing_enqueued;
    if (accepted) client->timing_enqueued += length;
    wayland_timing::note(wayland_timing::Enqueue, client->timing_id, uint32_t(length), accepted,
                         first, client->timing_enqueued);
#endif
    return accepted;
}

bool emit_fd(void *context, const void *bytes, size_t length, int fd)
{
    auto *client = static_cast<Client *>(context);
    bool accepted = client->output.append(transport(client), bytes, length, fd);
#ifdef XJ380_WAYLAND_INPUT_TIMING
    uint64_t first = client->timing_enqueued;
    if (accepted) client->timing_enqueued += length;
    wayland_timing::note(wayland_timing::Enqueue, client->timing_id, uint32_t(length), accepted,
                         first, client->timing_enqueued, 1);
#endif
    return accepted;
}

bool seat_ready(void *context)
{
    return context && static_cast<Client *>(context)->keymap_fd >= 0 && keymap_size > 1;
}

bool load_keymap()
{
    const char path[] = "/system/resources/linux-gui/xkb-us-keymap";
    int source = int(call(SYS_OPEN, uint64_t(path), 02000000));
    if (source < 0) return false;
    struct stat information = {};
    bool valid = call(SYS_FSTAT, source, uint64_t(&information)) == 0 &&
                 information.st_size > 16 && information.st_size < 1024 * 1024;
    size_t size = valid ? size_t(information.st_size) : 0;
    auto *bytes = valid ? static_cast<uint8_t *>(malloc(size + 1)) : nullptr;
    if (!bytes) valid = false;
    for (size_t offset = 0; valid && offset < size;)
    {
        int64_t count = call(SYS_READ, source, uint64_t(bytes + offset), size - offset);
        if (count == -4) continue;
        if (count <= 0) { valid = false; break; }
        offset += size_t(count);
    }
    close_fd(nullptr, source);
    valid = valid && !memcmp(bytes, "xkb_keymap", 10) && !memchr(bytes, 0, size);
    if (!valid) { free(bytes); return false; }
    bytes[size] = 0;
    keymap_bytes = bytes;
    keymap_size = uint32_t(size + 1);
    return true;
}

int create_size_sealed_file(const char *name, const void *data, size_t size)
{
    const auto *bytes = static_cast<const uint8_t *>(data);
    int fd = int(call(SYS_MEMFD_CREATE, uint64_t(name), 3));
    bool valid = fd >= 0 && call(SYS_FTRUNCATE, fd, size) == 0;
    for (size_t offset = 0; valid && offset < size;)
    {
        int64_t count = call(SYS_WRITE, fd, uint64_t(bytes + offset), size - offset);
        if (count == -4) continue;
        if (count <= 0) { valid = false; break; }
        offset += size_t(count);
    }
    // The kernel implements size seals. Give each recipient a fresh file so
    // writes through an exported descriptor cannot affect another client.
    valid = valid && call(SYS_LSEEK, fd, 0, 0) == 0 && call(SYS_FCNTL, fd, 1033, 7) == 0;
    if (!valid) { if (fd >= 0) close_fd(nullptr, fd); return -1; }
    return fd;
}

int create_keymap()
{
    return keymap_bytes ? create_size_sealed_file("XJ380 Wayland keymap", keymap_bytes, keymap_size) : -1;
}

int create_format_table(void *, const void *data, size_t size)
{
    return create_size_sealed_file("XJ380 Wayland DMA-BUF formats", data, size);
}

bool enable_native_dmabuf(Session *session)
{
    constexpr char path[] = "/dev/dri/renderD128";
    if (!xjwayland::enable_render_node(session, path)) return false;
    struct stat node = {};
    if (call(SYS_STAT, uint64_t(path), uint64_t(&node)) == 0 && S_ISCHR(node.st_mode) && node.st_rdev)
        return xjwayland::enable_dmabuf_feedback(session, uint64_t(node.st_rdev), create_format_table);
    return true;
}

void *map(void *, int fd, size_t bytes)
{
    struct stat information = {};
    if (call(SYS_FSTAT, fd, uint64_t(&information)) < 0 || information.st_size < 0 ||
        uint64_t(information.st_size) < bytes) return nullptr;
    int64_t address = call(SYS_MMAP, 0, bytes, 1, 1, fd, 0);
    return address > 0 ? reinterpret_cast<void *>(address) : nullptr;
}

void unmap(void *, void *address, size_t bytes) { call(SYS_MUNMAP, uint64_t(address), bytes); }

uint32_t milliseconds(void *)
{
    struct { int64_t seconds, nanoseconds; } time = {};
#ifdef XJ380_WAYLAND_INPUT_TIMING
    uint64_t before = wayland_timing::ticks();
#endif
    if (call(228, 1, uint64_t(&time)) < 0) return 0;
#ifdef XJ380_WAYLAND_INPUT_TIMING
    wayland_timing::note(wayland_timing::Clock, 0, 0, 0, before,
                         uint64_t(time.seconds) * 1000000000ULL + uint64_t(time.nanoseconds));
#endif
    return uint32_t(uint64_t(time.seconds) * 1000 + uint64_t(time.nanoseconds) / 1000000);
}

template<unsigned index> void receive_event(UINT64 type, UINT64 high, UINT64 low)
{
    if (type != MSG_RESIZE && type != MSG_CLOSE && type != MSG_CHAR &&
        (type < MSG_WAYLAND_FOCUS || type > MSG_WAYLAND_AXIS) && !(type & XPOINTER_CAPTURE_FLAG)) return;
    unsigned write = __atomic_load_n(&event_write, __ATOMIC_RELAXED), next = (write + 1) % event_limit;
    if (next == __atomic_load_n(&event_read, __ATOMIC_ACQUIRE))
    { __atomic_store_n(&event_overflow, true, __ATOMIC_RELEASE); return; }
#ifdef XJ380_WAYLAND_INPUT_TIMING
    event_received_ticks[write] = wayland_timing::ticks();
#endif
    events[write] = {index, type, high, low};
    __atomic_store_n(&event_write, next, __ATOMIC_RELEASE);
}

MsgPrcor callbacks[window_limit] = {
    receive_event<0>, receive_event<1>, receive_event<2>, receive_event<3>,
    receive_event<4>, receive_event<5>, receive_event<6>, receive_event<7>,
    receive_event<8>, receive_event<9>, receive_event<10>, receive_event<11>,
    receive_event<12>, receive_event<13>, receive_event<14>, receive_event<15>,
    receive_event<16>, receive_event<17>, receive_event<18>, receive_event<19>,
    receive_event<20>, receive_event<21>, receive_event<22>, receive_event<23>,
    receive_event<24>, receive_event<25>, receive_event<26>, receive_event<27>,
    receive_event<28>, receive_event<29>, receive_event<30>, receive_event<31>
};

NativeWindow *find_window(Client *client, uint32_t surface)
{
    for (auto &window : windows) if (window.client == client && window.surface == surface) return &window;
    return nullptr;
}

// Protocol object IDs and native window slots can be reused. Issue a fresh
// token for each editor, and keep it stable across caret-only updates.
void set_text_context(NativeWindow *window, uint32_t control, int64_t x, int64_t y, bool password = false)
{
    if (!window || (control && window != keyboard_window)) return;
    if (!control && !window->text_control) return;
    XImeContext context = {};
    context.size = sizeof(context);
    context.version = XIME_ABI_VERSION;
    context.window = window->handle;
    if (control && !password)
    {
        if (!window->ime_token || control != window->text_control)
        {
            if (!++next_ime_token) ++next_ime_token;
            window->ime_token = next_ime_token;
        }
        context.control = window->ime_token;
        context.flags = XIME_CONTEXT_ENABLED;
        context.caret_x = x < 0 ? 0 : x > 16384 ? 16384 : int32_t(x);
        context.caret_y = y < 0 ? 0 : y > 16384 ? 16384 : int32_t(y);
    }
    else
    {
        window->ime_token = 0;
        if (password) context.flags = XIME_CONTEXT_PASSWORD;
    }
    window->text_control = control;
    if (xapi_ImeSetContext(&context) < 0)
    {
        // Never deliver a pending commit into a different editor on failure.
        window->ime_token = 0;
        serial("WAYLAND_NATIVE_IME_CONTEXT_FAILED\n");
    }
}

#ifdef XJ380_XWAYLAND_ADAPTER
void x11_text_context(void *, uint32_t surface, uint32_t control, int32_t x, int32_t y)
{
    NativeWindow *window = find_window(&clients[0], surface);
    if (!window) return;
    // Chromium supplies its first caret rectangle on the first raw key.
    if (x == 0 && y == 0) { x = window->pointer_x; y = window->pointer_y; }
    set_text_context(window, control, x, y);
}
#else
void wayland_text_context(void *context, uint32_t surface, const xjwayland::TextInputState &state)
{
    NativeWindow *window = find_window(static_cast<Client *>(context), surface);
    if (!window) return;
    set_text_context(window, state.enabled ? state.control : 0, int64_t(state.x) - window->frame_x,
                     int64_t(state.y) + state.height - window->frame_y, state.password);
}
#endif

bool commit_native_text(NativeWindow &window, const NativeEvent &event)
{
    if (&window != keyboard_window || !window.ime_token || event.high != window.ime_token) return true;
    char text[5] = {};
    memcpy(text, &event.low, 4);
    size_t length = ime_utf8_scalar_bytes(text, 4);
    if (!length || ime_utf8_pack(text, length) != event.low) return true;
#ifdef XJ380_XWAYLAND_ADAPTER
    return xjx11::commit_text(x11_manager, window.surface, window.text_control, uint32_t(event.low));
#else
    return xjwayland::commit_text(window.client->session, window.surface, text);
#endif
}

bool native_pointer_lock(void *context, uint32_t surface)
{
    NativeWindow *window = find_window(static_cast<Client *>(context), surface);
    if (!window || keyboard_window != window || pointer_window != window || window->native_grab) return false;
    int64_t token = xapi_WindowControl(window->handle, XWINDOW_POINTER_LOCK, 0);
    if (token <= 0 || uint64_t(token) > XPOINTER_CAPTURE_TOKEN_MASK)
    {
        static unsigned pending_reports;
        if (native_input_trace && pending_reports < 16)
        {
            ++pending_reports;
            char message[128];
            snprintf(message, sizeof(message), "WAYLAND_NATIVE_CAPTURE_PENDING surface=%u result=%lld\n",
                     surface, (long long)token);
            serial(message);
        }
        return false;
    }
    window->capture_token = uint32_t(token);
    char message[128];
    snprintf(message, sizeof(message), "WAYLAND_NATIVE_CAPTURE_LOCK surface=%u token=%u\n",
             surface, window->capture_token);
    serial(message);
    return true;
}

void native_pointer_unlock(void *context, uint32_t surface)
{
    NativeWindow *window = find_window(static_cast<Client *>(context), surface);
    if (!window || !window->capture_token) return;
    uint32_t token = window->capture_token;
    window->capture_token = 0;
    // A security/focus/device transition may already have revoked it. The
    // token makes this idempotent and prevents releasing a subsequent lease.
    xapi_WindowControl(window->handle, XWINDOW_POINTER_RELEASE, token);
}

bool native_pointer_lost(NativeWindow &window)
{
    native_pointer_unlock(window.client, window.surface);
    if (pointer_window != &window) return true;
    pointer_window = nullptr;
    return xjwayland::pointer_motion(window.client->session, 0, 0, 0, milliseconds(nullptr));
}

bool poll_native_pointer(NativeWindow &window)
{
    if (!window.capture_token) return true;
    int64_t token = xapi_WindowControl(window.handle, XWINDOW_POINTER_STATUS, 0);
    return token == int64_t(window.capture_token) || native_pointer_lost(window);
}

bool enable_native_pointer(Client &client)
{
    if (!client.session) return false;
    const int64_t capabilities = xapi_WindowControl(0, XWINDOW_POINTER_CAPABILITIES, 0);
    if (native_input_trace)
    {
        char message[128];
        snprintf(message, sizeof(message), "WAYLAND_NATIVE_POINTER capabilities=%lld\n", (long long)capabilities);
        serial(message);
    }
    // Registry globals describe the implemented native API, not whether a
    // relative device has reported yet. Freeze them before the first request;
    // native_pointer_lock still requires actual source readiness and capture.
    if (capabilities < 0 || !(unsigned(capabilities) & XPOINTER_CAP_INTERFACE)) return true;
    return xjwayland::enable_relative_pointer(client.session) &&
           xjwayland::enable_pointer_constraints(client.session, {native_pointer_lock, native_pointer_unlock});
}

void hide(void *context, uint32_t surface)
{
    NativeWindow *window = find_window(static_cast<Client *>(context), surface);
    if (!window) return;
    set_text_context(window, 0, 0, 0);
    native_pointer_unlock(context, surface);
    if (keyboard_window == window)
    {
#ifdef XJ380_XWAYLAND_ADAPTER
        xjx11::restore_transient_parent(x11_manager, surface);
#endif
        keyboard_window = nullptr;
    }
    if (pointer_window == window) pointer_window = nullptr;
    char message[160];
    snprintf(message, sizeof(message),
             "WAYLAND_WINDOW_FRAMES surface=%u frames=%u gpu=%u cpu=%u capture_reads=%u\n",
             surface, window->frame_count, window->gpu_frames, window->cpu_frames, window->capture_reads);
    serial(message);
    if (window->gpu_scale_fallbacks || window->gpu_geometry_fallbacks || window->gpu_publish_fallbacks)
    {
        snprintf(message, sizeof(message),
                 "WAYLAND_GPU_FALLBACKS surface=%u scale=%u geometry=%u publish=%u\n",
                 surface, window->gpu_scale_fallbacks, window->gpu_geometry_fallbacks,
                 window->gpu_publish_fallbacks);
        serial(message);
    }
    xapi_CloseWindow(window->handle);
    *window = {};
    for (const auto &other : windows)
        if (other.handle && other.cpu_frames) return;
    software_pixels.reset();
}

void title(void *context, uint32_t surface, const char *text)
{
    NativeWindow *window = find_window(static_cast<Client *>(context), surface);
    if (window) xapi_SetWindowTitle(window->handle, const_cast<char *>(text));
}

bool window_action(void *context, uint32_t surface, xjwayland::WindowAction action, uint32_t edges,
                    xjwayland::WindowState &actual)
{
    NativeWindow *window = find_window(static_cast<Client *>(context), surface);
    if (!window) return false;
    uint32_t operation;
    switch (action)
    {
    case xjwayland::Move: operation = XWINDOW_MOVE; break;
    case xjwayland::Resize: operation = XWINDOW_RESIZE; break;
    case xjwayland::Minimize: operation = XWINDOW_MINIMIZE; break;
    case xjwayland::Maximize: operation = XWINDOW_MAXIMIZE; break;
    case xjwayland::Restore: operation = XWINDOW_RESTORE; break;
    default: return false;
    }
    int64_t state = xapi_WindowControl(window->handle, operation, edges);
    if (state < 0) return false;
    UINT64 width = 0, height = 0;
    xapi_GetWindowSize(window->handle, &width, &height);
    if (!width || !height || width > 8192 || height > 8192) return false;
    actual = {uint32_t(width), uint32_t(height), (state & XWINDOW_STATE_MAXIMIZED) != 0,
               (state & XWINDOW_STATE_RESIZING) != 0};
    if (action == xjwayland::Move || action == xjwayland::Resize)
    {
        window->native_grab = true;
        // The protocol core withdraws pointer focus after this callback.
        // Mirror that here: the compositor owns the physical release during
        // its move/resize. Forwarding it to the old surface would contradict
        // the core's focus check and retire an otherwise healthy client.
        if (pointer_window == window) pointer_window = nullptr;
    }
    char message[128];
    snprintf(message, sizeof(message), "WAYLAND_WINDOW_ACTION surface=%u operation=%u size=%ux%u state=%u\n",
             surface, operation, actual.width, actual.height, unsigned(state));
    serial(message);
    return true;
}

void note_gpu_fallback(NativeWindow &window, const xjwayland::Frame &frame,
                       uint32_t width, uint32_t height, int64_t publication_result)
{
    const char *reason;
    if (frame.scale != 1)
    {
        ++window.gpu_scale_fallbacks;
        reason = "scale";
    }
    else if (uint32_t(frame.content_width) != width || uint32_t(frame.content_height) != height)
    {
        ++window.gpu_geometry_fallbacks;
        reason = "geometry";
    }
    else
    {
        ++window.gpu_publish_fallbacks;
        reason = "publish";
    }
    // Keep the complete per-window totals and a bounded set of fallback
    // details without enabling noisy native input tracing. CPU fallbacks are
    // exceptional, so these records do not add work to the normal GPU path.
    unsigned count = window.gpu_scale_fallbacks + window.gpu_geometry_fallbacks + window.gpu_publish_fallbacks;
    if (count > 16) return;
    char message[256];
    snprintf(message, sizeof(message),
             "WAYLAND_GPU_FALLBACK surface=%u frame=%u reason=%s buffer=%ux%u content=%dx%d "
             "origin=%d,%d scale=%u native=%ux%u result=%lld\n",
             window.surface, window.frame_count + 1, reason, frame.width, frame.height,
             frame.content_width, frame.content_height, frame.x, frame.y, frame.scale,
             width, height, (long long)publication_result);
    serial(message);
}

bool present(void *context, uint32_t surface, const xjwayland::Frame &frame)
{
    auto *client = static_cast<Client *>(context);
#ifdef XJ380_WAYLAND_INPUT_TIMING
    wayland_timing::PresentScope timing(client->timing_id, surface, frame.width, frame.height);
#endif
    NativeWindow *window = find_window(client, surface);
#ifndef XJ380_XWAYLAND_ADAPTER
    if (window && window->decoration != frame.decoration)
    {
        // The frame type is selected at creation. Apply the newly acknowledged
        // decoration mode on this commit, using its retained frame.
        hide(context, surface);
        window = nullptr;
    }
#endif
    if (!window)
    {
        unsigned slot = 0;
        while (slot < window_limit && windows[slot].handle) ++slot;
        if (slot == window_limit) return false;
        window = &windows[slot];
        XWINDOW description = {uint32_t(frame.content_width), uint32_t(frame.content_height),
                               const_cast<char *>(frame.title),
                               uint8_t(XWIN_NORMAL | (frame.decoration == xjwayland::ClientSide ? XWIN_CLIENT_DECORATED : 0) |
                                       XWIN_SUPPORT_RESIZEABLE | XWIN_CLIENT_CLOSE_REQUEST |
                                       (seat_ready(client) ? XWIN_WAYLAND_INPUT : 0))};
        HDLE handle = 0;
#ifdef XJ380_XWAYLAND_ADAPTER
        XWindowPopupPlacement popup = {};
        uint32_t parent = keyboard_window && keyboard_window->client == client ? keyboard_window->surface : 0;
        bool is_popup = xjx11::popup_offset(x11_manager, surface, parent, popup.x, popup.y);
        if (native_input_trace)
        {
            char message[104];
            snprintf(message, sizeof(message), "X11_NATIVE_MAP surface=%u parent=%u popup=%u\n",
                     surface, parent, unsigned(is_popup));
            serial(message);
        }
        if (is_popup)
        {
            // Menus and completion lists take pointer input without causing
            // wl_keyboard.leave or X11 FocusOut on the editing window.
            popup.owner = keyboard_window->handle;
            description.sets = XWIN_WAYLAND_POPUP | XWIN_CLIENT_DECORATED | XWIN_WAYLAND_INPUT;
            struct { XWINDOW base; XWindowPopupPlacement placement; } request = {description, popup};
            xapi_CreateWindow(&handle, &request.base);
            // Focus may have changed while Xwayland was committing the popup.
            // A stale request must not retire the entire shared connection.
            if (!handle) return true;
            if (native_input_trace)
            {
                char message[128];
                snprintf(message, sizeof(message), "X11_NATIVE_POPUP surface=%u owner=%u offset=%d,%d\n",
                         surface, keyboard_window->surface, popup.x, popup.y);
                serial(message);
            }
        }
        else
#endif
        xapi_CreateWindow(&handle, &description);
        if (!handle) return false;
        int64_t capabilities = xapi_WindowControl(handle, XWINDOW_QUERY, 0);
        if (frame.decoration == xjwayland::ClientSide &&
            (capabilities < 0 || (capabilities & XWINDOW_STATE_CLIENT_DECORATED) == 0))
        {
            xapi_CloseWindow(handle);
            serial("WAYLAND_NATIVE_CSD_UNAVAILABLE\n");
            return false;
        }
        *window = {client, surface, handle};
        window->decoration = frame.decoration;
        SetMsgPrcor(handle, callbacks[slot]);
        serial("WAYLAND_NATIVE_WINDOW\n");
    }
    window->frame_x = frame.x;
    window->frame_y = frame.y;
    UINT64 width = 0, height = 0;
    xapi_GetWindowSize(window->handle, &width, &height);
    if (!width || !height || width > 8192 || height > 8192) return false;
    int64_t publication_result = 0;
    if (frame.capture && frame.scale == 1)
    {
        auto *capture = static_cast<native_dmabuf::Capture *>(frame.capture);
        XWindowGpuImage request{XWINDOW_GPU_VERSION, 0, window->handle, capture->fd, 0,
                               uint32_t(frame.content_width), uint32_t(frame.content_height), frame.x, frame.y};
        publication_result = call(XAPI_WINDOW_GPU_IMAGE, XWINDOW_GPU_PUBLISH_CLIPPED, uint64_t(&request));
        // Older kernels reject the additive operation. Keep their exact-size
        // publication path without weakening source validation or using live
        // producer pixels after release. New kernels need only one call/frame.
        if (publication_result == -EINVAL && uint32_t(frame.content_width) == width &&
            uint32_t(frame.content_height) == height)
            publication_result = call(XAPI_WINDOW_GPU_IMAGE, XWINDOW_GPU_PUBLISH, uint64_t(&request));
        if (!publication_result)
        {
            ++window->gpu_frames;
            if (++window->frame_count <= 2)
            {
                char message[128];
                snprintf(message, sizeof(message), "WAYLAND_GPU_FRAME surface=%u size=%ux%u cpu_snapshot=0\n",
                         surface, uint32_t(width), uint32_t(height));
                serial(message);
            }
            return true;
        }
    }
    // Scale/geometry mismatch and a declined GPU publication use this exact
    // immutable capture, never the released producer buffer's current pixels.
    uint8_t *snapshot = nullptr;
    const uint8_t *frame_pixels = frame.pixels;
    ++window->cpu_frames;
    if (frame.capture)
    {
        note_gpu_fallback(*window, frame, uint32_t(width), uint32_t(height), publication_result);
        ++window->capture_reads;
        snapshot = static_cast<uint8_t *>(malloc(size_t(frame.width) * frame.height * 4));
        if (!snapshot || !native_dmabuf::read_capture(frame.capture, snapshot))
        {
            free(snapshot);
            return false;
        }
        frame_pixels = snapshot;
    }
    static_assert(sizeof(XCOLORA) == 4, "native RGBA pixel layout");
    auto *pixels = reinterpret_cast<XCOLORA *>(
        software_pixels.convert(frame, frame_pixels, uint32_t(width), uint32_t(height)));
    if (!pixels) { free(snapshot); return false; }
    const INT64 paint = xapi_BeginPaint(window->handle, uint32_t(width), uint32_t(height));
    INT64 result = paint;
    if (paint > 0)
    {
        xapi_WriteBufferA(HDLE(paint), 0, 0, uint32_t(width), uint32_t(height), pixels);
        result = xapi_EndPaint(window->handle, HDLE(paint));
    }
    const bool success = paint > 0 && result == 0;
    software_pixels.finish();
    if (++window->frame_count <= 2)
    {
        char message[128];
        uint32_t first = 0, middle = 0;
        memcpy(&first, frame_pixels, sizeof(first));
        const uint8_t *center = frame_pixels + size_t(frame.y + frame.content_height / 2) * frame.scale * frame.stride +
                                size_t(frame.x + frame.content_width / 2) * frame.scale * 4;
        memcpy(&middle, center, sizeof(middle));
        snprintf(message, sizeof(message), "WAYLAND_FRAME surface=%u size=%ux%u first=%x center=%x presented=%u\n",
                 surface, frame.width, frame.height, first, middle, success ? 1 : 0);
        serial(message);
    }
    free(snapshot);
    // A resize can invalidate the measured size before BeginPaint or the
    // backing generation before EndPaint. Drop the stale frame and let the
    // client submit its next commit without disconnecting the whole session.
    return success || result == -EAGAIN;
}

void retire(Client &client)
{
    if (client.session) xjwayland::destroy(client.session);
    if (client.fd >= 0) close_fd(nullptr, client.fd);
    client.session = nullptr;
    client.fd = -1;
    client.output.reset(transport(&client));
    if (client.keymap_fd >= 0) close_fd(nullptr, client.keymap_fd);
    client.keymap_fd = -1;
}

bool dispatch_requests(Client &client, const void *bytes, size_t length, const int *fds, size_t count)
{
#ifdef XJ380_WAYLAND_INPUT_TIMING
    wayland_timing::note(wayland_timing::ReceiveBegin, client.timing_id, uint32_t(length), uint32_t(count));
#endif
    // One complete request is the scheduling boundary. In particular, a
    // received batch of commits must not defer input for all of its paints.
    client.pending = xjwayland::feed_budgeted(client.session, bytes, length, fds, count, 1);
    bool accepted = client.pending != xjwayland::FeedResult::Failed;
#ifdef XJ380_WAYLAND_INPUT_TIMING
    wayland_timing::note(wayland_timing::ReceiveDone, client.timing_id, uint32_t(length), accepted);
#endif
    return accepted;
}

bool receive(Client &client)
{
    // Drain retained wire/FD ownership before receiving another socket chunk.
    // Incomplete headers, bodies or FD-bearing requests explicitly need input.
    if (client.pending == xjwayland::FeedResult::Buffered)
        return dispatch_requests(client, nullptr, 0, nullptr, 0);
    uint8_t bytes[8192];
    alignas(8) uint8_t ancillary[16 + 64 * sizeof(int)] = {};
    Vector vector = {bytes, sizeof(bytes)};
    Message message = {nullptr, 0, &vector, 1, ancillary, sizeof(ancillary), 0};
    int64_t received = call(47, client.fd, uint64_t(&message), 0x40000040);
    if (received == -11 || received == -4) return true;
    if (received <= 0) return false;
    int fds[64];
    size_t count = 0, offset = 0;
    bool valid = message.control_length <= sizeof(ancillary);
    while (offset + sizeof(Control) <= message.control_length && valid)
    {
        Control header;
        memcpy(&header, ancillary + offset, sizeof(header));
        if (header.length < sizeof(Control) || header.length > message.control_length - offset ||
            header.level != 1 || header.type != 1 || (header.length - sizeof(Control)) % sizeof(int))
        { valid = false; break; }
        size_t extra = (header.length - sizeof(Control)) / sizeof(int);
        if (extra > 64 - count) { valid = false; break; }
        memcpy(fds + count, ancillary + offset + sizeof(Control), extra * sizeof(int));
        count += extra;
        offset += (header.length + 7) & ~size_t(7);
    }
    if (!valid || (message.flags & 8))
    {
        for (size_t index = 0; index < count; ++index) close_fd(nullptr, fds[index]);
        return false;
    }
    return dispatch_requests(client, bytes, size_t(received), fds, count);
}

bool flush(Client &client)
{
    return client.output.flush(transport(&client));
}

bool focus_keyboard(NativeWindow *window)
{
    if (keyboard_window == window) return true;
    set_text_context(keyboard_window, 0, 0, 0);
    if (keyboard_window && keyboard_window->client->session &&
        !xjwayland::keyboard_focus(keyboard_window->client->session, 0)) return false;
    if (keyboard_window) memset(keyboard_window->keys, 0, sizeof(keyboard_window->keys));
    keyboard_window = window;
#ifdef XJ380_XWAYLAND_ADAPTER
    if (!xjx11::focus(x11_manager, window ? window->surface : 0)) return false;
#endif
    return !window || xjwayland::keyboard_focus(window->client->session, window->surface);
}

bool pointer_motion(NativeWindow &window, int32_t x, int32_t y, uint32_t time)
{
    if (pointer_window != &window && pointer_window && pointer_window->client->session &&
        !xjwayland::pointer_motion(pointer_window->client->session, 0, 0, 0, time)) return false;
    pointer_window = &window;
    window.pointer_x = x;
    window.pointer_y = y;
    int64_t surface_x = int64_t(x) + window.frame_x, surface_y = int64_t(y) + window.frame_y;
    if (surface_x < -0x7fffff || surface_x > 0x7fffff || surface_y < -0x7fffff || surface_y > 0x7fffff)
        return false;
    return xjwayland::pointer_motion(window.client->session, window.surface,
                                     int32_t(surface_x * 256), int32_t(surface_y * 256), time);
}

bool update_modifiers(NativeWindow &window, uint32_t flags)
{
    uint32_t depressed = ((flags & XIME_MOD_SHIFT) ? 1 : 0) | ((flags & XIME_MOD_CTRL) ? 4 : 0) |
                         ((flags & XIME_MOD_ALT) ? 8 : 0) | ((flags & XIME_MOD_WIN) ? 64 : 0);
    return xjwayland::keyboard_modifiers(window.client->session, window.surface, depressed, 0,
                                         (flags & XIME_MOD_CAPS) ? 2 : 0, 0);
}

void trace_native_event(NativeWindow &window, const NativeEvent &event, const char *phase)
{
    if (event.type == MSG_CHAR) return;
    // A rejected native event retires the connection. Preserve the failing
    // event and transport pressure even when verbose input tracing is off.
    if (!native_input_trace && strcmp(phase, "failed")) return;
    if (native_input_trace_count >= 1024)
    {
        native_input_trace = false;
        if (native_input_trace_count == 1024)
        {
            ++native_input_trace_count;
            serial("WAYLAND_NATIVE_TRACE_LIMIT\n");
        }
        return;
    }
    ++native_input_trace_count;
    // Optional, bounded diagnostics run on the service thread, outside the
    // producer queue. QUERY reads actual desktop state without changing it.
    int64_t state = xapi_WindowControl(window.handle, XWINDOW_QUERY, 0);
    char text[448];
    snprintf(text, sizeof(text),
             "WAYLAND_NATIVE_INPUT phase=%s surface=%u event=%llu high=%llu low=%llu "
             "grab=%u pointer=%u keyboard=%u state=%lld frame=%d,%d output=%llu fds=%u error=%.64s\n",
             phase, window.surface, (unsigned long long)event.type, (unsigned long long)event.high,
             (unsigned long long)event.low, unsigned(window.native_grab),
             pointer_window ? pointer_window->surface : 0, keyboard_window ? keyboard_window->surface : 0,
             (long long)state, window.frame_x, window.frame_y,
             (unsigned long long)(window.client->output.end - window.client->output.begin),
             window.client->output.descriptor_count, xjwayland::last_error(window.client->session));
    serial(text);
}

bool dispatch_event(NativeWindow &window, const NativeEvent &event)
{
    Session *session = window.client->session;
    if (event.type == MSG_CHAR) return commit_native_text(window, event);
    if (event.type & XPOINTER_CAPTURE_FLAG)
    {
        XPointerCaptureEvent input = {};
        if (!xpointer_decode_capture(event.type, event.high, event.low, &input)) return false;
        constexpr int64_t coordinate_min = -2147483647LL - 1, coordinate_max = 2147483647LL;
        if (input.token != window.capture_token) return true;
        if (input.kind == XPOINTER_CAPTURE_CANCEL || pointer_window != &window)
            return native_pointer_lost(window);
        if (input.kind == XPOINTER_CAPTURE_MOTION)
        {
            const int64_t dx = int64_t(input.x) * 256, dy = int64_t(input.y) * 256;
            if (dx < coordinate_min || dx > coordinate_max || dy < coordinate_min || dy > coordinate_max) return false;
            return xjwayland::pointer_relative_motion(session, window.surface, input.timestamp_ns / 1000,
                                                      int32_t(dx), int32_t(dy), int32_t(dx), int32_t(dy));
        }
        const uint32_t captured_time = uint32_t(input.timestamp_ns / 1000000);
        if (input.kind == XPOINTER_CAPTURE_BUTTON)
            return (input.x >= 0x110 && input.x <= 0x112 && (input.y == 0 || input.y == 1)) &&
                   xjwayland::pointer_button(session, window.surface, uint32_t(input.x), input.y != 0,
                                             captured_time);
        const int64_t value = -int64_t(input.x) * 10 * 256;
        return value >= coordinate_min && value <= coordinate_max &&
               xjwayland::pointer_axis(session, window.surface, 0, int32_t(value), captured_time);
    }
    uint32_t time = milliseconds(nullptr);
#ifdef XJ380_XWAYLAND_ADAPTER
    if (event.type == MSG_CLOSE) return xjx11::close(x11_manager, window.surface);
    if (event.type == MSG_RESIZE)
        return xjx11::resize(x11_manager, window.surface, uint32_t(event.high), uint32_t(event.low));
#else
    if (event.type == MSG_CLOSE) return xjwayland::request_close(session, window.surface);
    if (event.type == MSG_RESIZE)
    {
        int64_t state = xapi_WindowControl(window.handle, XWINDOW_QUERY, 0);
        return state >= 0 && xjwayland::resize(session, window.surface, uint32_t(event.high), uint32_t(event.low),
                   (state & XWINDOW_STATE_MAXIMIZED) != 0, (state & XWINDOW_STATE_RESIZING) != 0);
    }
#endif
    if (event.type == MSG_WAYLAND_FOCUS)
        return event.high ? focus_keyboard(&window) && update_modifiers(window, uint32_t(event.low)) :
                            (keyboard_window != &window || focus_keyboard(nullptr));
    if (event.type == MSG_WAYLAND_KEYDOWN || event.type == MSG_WAYLAND_KEYUP)
    {
        if (event.high == 0 || event.high > 767 || !focus_keyboard(&window)) return false;
        uint32_t key = uint32_t(event.high), flags = uint32_t(event.low);
        // Focus changes clear the per-window key bitmap. A subsequent unmatched
        // release must still refresh modifiers, or Ctrl/Alt can remain stuck.
        bool pressed = event.type == MSG_WAYLAND_KEYDOWN;
        uint8_t &bits = window.keys[key / 8], mask = uint8_t(1U << (key % 8));
        if (bool(bits & mask) == pressed) return update_modifiers(window, flags); // Client implements key repeat.
        if (pressed) bits |= mask; else bits &= ~mask;
        // Wayland requires modifier changes caused by a key to follow that key.
        // The next ordinary key then observes the updated modifier state.
        return xjwayland::keyboard_key(session, window.surface, key, pressed, time) &&
               update_modifiers(window, flags);
    }
    if (event.type == MSG_WAYLAND_MOTION)
    {
        if (window.native_grab)
        {
            int64_t state = xapi_WindowControl(window.handle, XWINDOW_QUERY, 0);
            if (state < 0) return false;
            if (state & (XWINDOW_STATE_MOVING | XWINDOW_STATE_RESIZING)) return true;
            window.native_grab = false;
            UINT64 width = 0, height = 0;
            xapi_GetWindowSize(window.handle, &width, &height);
            if (int64_t(event.high) < 0 || int64_t(event.low) < 0 || event.high >= width || event.low >= height)
                return true;
        }
        return pointer_motion(window, int32_t(event.high), int32_t(event.low), time);
    }
    if (event.type == MSG_WAYLAND_LEAVE)
    {
        if (pointer_window != &window) return true;
        pointer_window = nullptr;
        return xjwayland::pointer_motion(session, 0, 0, 0, time);
    }
    if (event.type == MSG_WAYLAND_BUTTON)
        return pointer_window != &window ||
               xjwayland::pointer_button(session, window.surface, uint32_t(event.high), event.low != 0, time);
    if (event.type == MSG_WAYLAND_AXIS)
    {
        int64_t value = -int64_t(event.high) * 10 * 256;
        if (value < -2147483647 || value > 2147483647) return false;
        return pointer_window != &window ||
               xjwayland::pointer_axis(session, window.surface, 0, int32_t(value), time);
    }
    return true;
}

void dispatch_native_events()
{
    while (__atomic_load_n(&event_read, __ATOMIC_RELAXED) != __atomic_load_n(&event_write, __ATOMIC_ACQUIRE))
    {
        unsigned read = __atomic_load_n(&event_read, __ATOMIC_RELAXED);
        NativeEvent event = events[read];
#ifdef XJ380_WAYLAND_INPUT_TIMING
        uint64_t received = event_received_ticks[read];
#endif
        __atomic_store_n(&event_read, (read + 1) % event_limit, __ATOMIC_RELEASE);
        NativeWindow &window = windows[event.window];
        if (!window.client || !window.client->session) continue;
#ifdef XJ380_WAYLAND_INPUT_TIMING
        uint64_t first = window.client->timing_enqueued;
        wayland_timing::note(wayland_timing::NativeDispatch, window.client->timing_id,
                             uint32_t(event.type), uint32_t(event.high), received, first,
                             event.type == MSG_CHAR ? 0 : event.low);
#endif
        trace_native_event(window, event, "before");
        bool accepted = dispatch_event(window, event);
#ifdef XJ380_WAYLAND_INPUT_TIMING
        wayland_timing::note(wayland_timing::DispatchDone, window.client->timing_id,
                             uint32_t(event.type), accepted, first, window.client->timing_enqueued, event.high);
#endif
        trace_native_event(window, event, accepted ? "after" : "failed");
        if (!accepted)
        { serial("WAYLAND_NATIVE_INPUT_FAILED\n"); retire(*window.client); }
    }
    if (__atomic_exchange_n(&event_overflow, false, __ATOMIC_ACQ_REL))
    { serial("WAYLAND_NATIVE_EVENT_OVERFLOW\n"); for (auto &client : clients) if (client.session) retire(client); }
    // Cancellation notifications share the bounded application channel. Poll
    // after draining it so failed delivery cannot leave a protocol lock active.
    for (auto &window : windows)
    {
        if (!window.client || !window.capture_token) continue;
        if (!poll_native_pointer(window)) retire(*window.client);
    }
}

void flush_clients()
{
    for (auto &client : clients)
        if (client.session && !flush(client))
        { serial("WAYLAND_CLIENT_OUTPUT_FAILED\n"); retire(client); }
}

constexpr int native_wait_ms = 4;

int wait_native_activity(int listener)
{
    pollfd descriptors[client_limit + 1] = {{listener, POLLIN, 0}};
    nfds_t count = 1;
    for (const auto &client : clients)
    {
        if (!client.session) continue;
        short events = POLLIN;
        if (client.output.begin != client.output.end) events |= POLLOUT;
        descriptors[count++] = {client.fd, events, 0};
    }
    return poll(descriptors, count, native_wait_ms);
}
} // namespace

extern "C" int main(int argc, char **argv, char **)
{
    for (auto &client : clients) client.fd = client.keymap_fd = -1;
    if (!load_keymap()) serial("WAYLAND_NATIVE_SEAT_UNAVAILABLE keymap\n");
    char directory[96], path[108];
    uint32_t uid = uint32_t(call(102));
    snprintf(directory, sizeof(directory), "/tmp/xj380-runtime-%u", uid);
    int64_t made = call(83, uint64_t(directory), 0700);
    if (made < 0 && made != -17) return 1;
    struct stat information = {};
    if (call(6, uint64_t(directory), uint64_t(&information)) < 0 || uint32_t(information.st_uid) != uid ||
        (information.st_mode & 0170000) != 0040000 || (information.st_mode & 077) != 0) return 1;
    snprintf(path, sizeof(path), "%s/wayland-0", directory);
    if (argc > 1 && argv[1])
    {
        if (strlen(argv[1]) >= sizeof(path)) return 1;
        strcpy(path, argv[1]);
    }
    native_input_trace = argc > 2 && argv[2] && !strcmp(argv[2], "--trace-native-input");
    struct { uint16_t family; char path[108]; } address = {1, {0}};
    strcpy(address.path, path);
    int listener = int(call(41, 1, 1 | 00004000 | 02000000, 0));
    if (listener < 0 || call(49, listener, uint64_t(&address), 2 + strlen(path) + 1) < 0 ||
        call(50, listener, 16) < 0) return 1;
    UINT32 width = 1280, height = 720;
    xapi_CaptureScreen(nullptr, 0, &width, &height);
    serial("WAYLAND_NATIVE_READY "); serial(path); serial("\n");
    native_wayland::DispatchBudget dispatch_budget;
    for (;;)
    {
        dispatch_native_events();
        flush_clients();
        int fd = int(call(288, listener, 0, 0, 00004000 | 02000000));
        if (fd >= 0)
        {
            struct { int pid; uint32_t uid, gid; } credentials = {};
            uint32_t size = sizeof(credentials);
            unsigned slot = 0;
            while (slot < client_limit && clients[slot].session) ++slot;
            if (slot == client_limit || call(55, fd, 1, 17, uint64_t(&credentials), uint64_t(&size)) < 0 ||
                size != sizeof(credentials) || credentials.uid != uid)
                close_fd(nullptr, fd);
            else
            {
                Client &client = clients[slot];
                client.pending = xjwayland::FeedResult::NeedsInput;
#ifdef XJ380_WAYLAND_INPUT_TIMING
                client.timing_id = ++next_timing_client;
                client.timing_enqueued = client.timing_sent = 0;
#endif
                client.fd = fd;
                client.peer_pid = credentials.pid;
                client.keymap_fd = create_keymap();
                const bool dmabuf_ready = native_dmabuf::available();
                xjwayland::Backend backend = {&client, emit, map, unmap, close_fd, present, hide, title,
                                              milliseconds, width, height, emit_fd, seat_ready,
                                              client.keymap_fd, keymap_size, window_action,
                                              dmabuf_ready ? &native_dmabuf::backend : nullptr};
                client.session = xjwayland::create(backend);
                if (!xjwayland::enable_server_decorations(client.session) || !enable_native_pointer(client) ||
#ifndef XJ380_XWAYLAND_ADAPTER
                    (seat_ready(&client) && !xjwayland::enable_text_input(client.session, {wayland_text_context})) ||
#endif
                    (dmabuf_ready && !enable_native_dmabuf(client.session)))
                    retire(client);
            }
        }
        for (auto &client : clients)
        {
            if (!client.session) continue;
            bool received = receive(client);
            // A rejected request queues wl_display.error. Try the nonblocking
            // flush even after rejection before retiring the connection.
            bool flushed = flush(client);
            if (!received || !flushed)
            {
                xjwayland::RequestInfo request = xjwayland::last_request(client.session);
                char detail[256];
                snprintf(detail, sizeof(detail),
                         "WAYLAND_CLIENT_END interface=%s object=%u opcode=%u bytes=%u "
                         "args=%u,%u,%u,%u count=%u error=%s peer_pid=%d fd=%d\n",
                         request.interface ? request.interface : "unknown", request.object, request.opcode, request.size,
                         request.arguments[0], request.arguments[1], request.arguments[2], request.arguments[3],
                         request.argument_count, xjwayland::last_error(client.session), client.peer_pid, client.fd);
                serial(detail);
                retire(client);
            }
            // Requests/backend callbacks have returned. Only now enter input
            // handling, then flush every affected connection before more work.
            dispatch_native_events();
            flush_clients();
        }
        bool buffered = false;
        for (const auto &client : clients)
            if (client.session && client.pending == xjwayland::FeedResult::Buffered) buffered = true;
        // Native callbacks have no descriptor. The bounded socket wait
        // still lets the next round service them when the wire is idle.
        int activity = buffered ? 1 : wait_native_activity(listener);
        // Yield after a busy dispatch budget without delaying ready requests.
        // If poll fails, retain a timed wait to avoid a tight retry loop.
        if (dispatch_budget.should_sleep(activity > 0) && activity != 0)
            xapi_Sleep(activity < 0 ? native_wait_ms : 0);
    }
}
