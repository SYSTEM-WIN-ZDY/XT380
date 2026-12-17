// SPDX-License-Identifier: Apache-2.0
// Build a separate service from the native adapter, sharing pixel/input code
// without changing the running Wayland service's ordinary client policy.
#define XJ380_XWAYLAND_ADAPTER 1
#define main unused_wayland_listener_main
#define present wayland_present
#include "../wayland/main.cpp"
#undef present
#undef main
#include "../linux_gui/x11.h"
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <xnet_runtime.h>
#include "render_mode.h"

namespace
{
struct GeometryObservation
{
    uint32_t surface, buffer_width, buffer_height, content_width, content_height;
    int32_t x, y;
    uint32_t scale, native_width, native_height;
    unsigned path;
    bool valid;
};

Client wm_client;
char control_path[108], authority_path[128], display_path[108];
int control_listener = -1, x_listener = -1, child_pid = -1;
bool request_glx, trace_geometry;
GeometryObservation geometry_observations[window_limit];

bool present(void *context, uint32_t surface, const xjwayland::Frame &frame)
{
    NativeWindow *before = find_window(static_cast<Client *>(context), surface);
    unsigned gpu_before = before ? before->gpu_frames : 0;
    unsigned cpu_before = before ? before->cpu_frames : 0;
    if (!wayland_present(context, surface, frame)) return false;

    NativeWindow *window = find_window(static_cast<Client *>(context), surface);
    if (!window) return true;
    UINT64 native_width = 0, native_height = 0;
    xapi_GetWindowSize(window->handle, &native_width, &native_height);
    unsigned path = window->gpu_frames != gpu_before ? 1U : window->cpu_frames != cpu_before ? 2U : 0U;
    size_t slot = size_t(window - windows);
    if (slot >= window_limit) return true;
    GeometryObservation &previous = geometry_observations[slot];
    bool changed = !previous.valid || previous.surface != surface ||
                   previous.buffer_width != uint32_t(frame.width) ||
                   previous.buffer_height != uint32_t(frame.height) ||
                   previous.content_width != uint32_t(frame.content_width) ||
                   previous.content_height != uint32_t(frame.content_height) || previous.x != frame.x ||
                   previous.y != frame.y || previous.scale != frame.scale ||
                   previous.native_width != uint32_t(native_width) ||
                   previous.native_height != uint32_t(native_height) || previous.path != path;
    if (!changed) return true;

    previous = {surface, uint32_t(frame.width), uint32_t(frame.height),
                uint32_t(frame.content_width), uint32_t(frame.content_height), frame.x, frame.y,
                frame.scale, uint32_t(native_width), uint32_t(native_height), path, true};
    char message[256];
    snprintf(message, sizeof(message),
             "X11_FRAME_GEOMETRY ms=%u surface=%u buffer=%ux%u content=%ux%u origin=%d,%d "
             "scale=%u native=%llux%llu path=%s\n",
             milliseconds(nullptr), surface, uint32_t(frame.width), uint32_t(frame.height),
             uint32_t(frame.content_width), uint32_t(frame.content_height), frame.x, frame.y,
             frame.scale, (unsigned long long)native_width, (unsigned long long)native_height,
             path == 1 ? "gpu" : path == 2 ? "cpu" : "none");
    serial(message);
    return true;
}

void trace_x11_geometry(void *, const xjx11::TraceEvent &event)
{
    char message[224];
    snprintf(message, sizeof(message),
             "X11_%s ms=%u seq=%u window=%u surface=%u size=%ux%u origin=%d,%d\n",
             event.kind == xjx11::ConfigureRequest ? "CONFIGURE_REQUEST" : "CONFIGURE_NOTIFY",
             milliseconds(nullptr), event.sequence, event.window, event.surface,
             event.width, event.height, event.x, event.y);
    serial(message);
}

int bind_listener(const char *path, bool nonblock)
{
    struct { uint16_t family; char path[108]; } address = {1, {0}};
    if (strlen(path) >= sizeof(address.path)) return -36;
    strcpy(address.path, path);
    int fd = int(call(41, 1, 1 | 02000000 | (nonblock ? 00004000 : 0), 0));
    if (fd < 0) return fd;
    int64_t bound = call(49, fd, uint64_t(&address), 2 + strlen(path) + 1);
    if (bound < 0) { close_fd(nullptr, fd); return int(bound); }
    if (call(50, fd, 16) < 0)
    { close_fd(nullptr, fd); call(87, uint64_t(path)); return -5; }
    return fd;
}

bool make_authority(unsigned display)
{
    uint8_t cookie[16], bytes[128] = {};
    if (xapi_secure_random(cookie, sizeof(cookie)) < 0) return false;
    size_t offset = 0;
    auto number = [&](unsigned value) { bytes[offset++] = uint8_t(value >> 8); bytes[offset++] = uint8_t(value); };
    auto field = [&](const void *data, size_t length)
    { number(unsigned(length)); memcpy(bytes + offset, data, length); offset += length; };
    char screen[16]; snprintf(screen, sizeof(screen), "%u", display);
    number(65535); // FamilyWild; socket ownership and the cookie restrict access.
    field("", 0); field(screen, strlen(screen)); field("MIT-MAGIC-COOKIE-1", 18); field(cookie, sizeof(cookie));
    int fd = int(call(2, uint64_t(authority_path), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    memset(cookie, 0, sizeof(cookie));
    if (fd < 0) return false;
    size_t done = 0;
    while (done < offset)
    {
        long written = call(1, fd, uint64_t(bytes + done), offset - done);
        if (written == -4) continue;
        if (written <= 0) break;
        done += size_t(written);
    }
    memset(bytes, 0, sizeof(bytes)); close_fd(nullptr, fd);
    if (done != offset) call(87, uint64_t(authority_path));
    return done == offset;
}

bool x11_window(void *, uint32_t surface, const char *name, bool mapped, bool decorated)
{
    return xjwayland::x11_window(clients[0].session, surface, name, mapped, decorated);
}

bool x11_pointer_drag(void *, uint32_t surface, uint32_t edges)
{
    Client &client = clients[0];
    NativeWindow *window = find_window(&client, surface);
    if (!window || pointer_window != window || window->native_grab || window->capture_token) return true;
    xjwayland::WindowState actual = {};
    if (!window_action(&client, surface, edges ? xjwayland::Resize : xjwayland::Move, edges, actual)) return true;
    // The compositor owns the rest of the physical gesture. Xwayland resets
    // its pressed buttons on the following pointer enter.
    return xjwayland::pointer_motion(client.session, 0, 0, 0, milliseconds(nullptr));
}

bool x11_window_action(void *, uint32_t surface, xjx11::WindowAction action, xjx11::WindowState &actual)
{
    NativeWindow *window = find_window(&clients[0], surface);
    if (!window) return false;
    uint32_t operation;
    switch (action)
    {
    case xjx11::Query: operation = XWINDOW_QUERY; break;
    case xjx11::Minimize: operation = XWINDOW_MINIMIZE; break;
    case xjx11::Maximize: operation = XWINDOW_MAXIMIZE; break;
    case xjx11::Restore: operation = XWINDOW_RESTORE; break;
    case xjx11::Activate: operation = XWINDOW_ACTIVATE; break;
    case xjx11::Fullscreen: operation = XWINDOW_FULLSCREEN; break;
    case xjx11::Unfullscreen: operation = XWINDOW_UNFULLSCREEN; break;
    default: return false;
    }
    int64_t flags = xapi_WindowControl(window->handle, operation, 0);
    UINT64 width = 0, height = 0;
    xapi_GetWindowSize(window->handle, &width, &height);
    if (flags < 0 || !width || !height || width > 8192 || height > 8192) return false;
    actual = {uint32_t(width), uint32_t(height), (flags & XWINDOW_STATE_MAXIMIZED) != 0,
               (flags & XWINDOW_STATE_FULLSCREEN) != 0};
    if (action == xjx11::Activate)
    {
        char message[128];
        snprintf(message, sizeof(message), "X11_NATIVE_ACTIVATE surface=%u size=%ux%u state=%u\n",
                 surface, actual.width, actual.height, unsigned(flags));
        serial(message);
    }
    return true;
}

bool enable_native_fullscreen(xjx11::Manager *manager)
{
    int64_t capabilities = xapi_WindowControl(0, XWINDOW_FULLSCREEN_CAPABILITIES, 0);
    if (capabilities < 0 || !(capabilities & XWINDOW_FULLSCREEN_CAP_MANAGED)) return true;
    if (!xjx11::enable_fullscreen(manager)) return false;
    serial("X11_NATIVE_FULLSCREEN_READY\n");
    return true;
}

constexpr int x11_wait_ms = 4;

int wait_x11_activity(const Client &wayland, const Client &wm, int ready_listener)
{
    auto events = [](const Client &channel) -> short
    {
        return POLLIN | (channel.output.begin != channel.output.end ? POLLOUT : 0);
    };
    pollfd channels[] = {{wayland.fd, events(wayland), 0}, {wm.fd, events(wm), 0}, {ready_listener, POLLIN, 0}};
    return poll(channels, sizeof(channels) / sizeof(channels[0]), x11_wait_ms);
}

int run_server(const linuxgui::Runtime &runtime, unsigned display)
{
    int wayland_pair[2] = {-1, -1}, wm_pair[2] = {-1, -1};
    if (call(53, 1, 1 | 02000000, 0, uint64_t(wayland_pair)) < 0) return 1;
    if (call(53, 1, 1 | 02000000, 0, uint64_t(wm_pair)) < 0)
    { close_fd(nullptr, wayland_pair[0]); close_fd(nullptr, wayland_pair[1]); return 1; }
    uint32_t parent = uint32_t(call(39));
    child_pid = int(call(57));
    if (child_pid == 0)
    {
        close_fd(nullptr, wayland_pair[0]); close_fd(nullptr, wm_pair[0]);
        // Only these explicitly selected FDs survive exec. The Wayland peer
        // is a private socketpair, so arbitrary clients cannot acquire an X11 role.
        if (call(72, wayland_pair[1], 2, 0) < 0 || call(72, wm_pair[1], 2, 0) < 0 ||
            call(72, x_listener, 2, 0) < 0) call(60, 126);
        call(157, 1, 15); // Best effort parent-death notification; EOF also tears down Wayland.
        if (uint32_t(call(110)) != parent) call(60, 126);
        char wayland_fd[16], wm_fd[16], listen_fd[16], screen[16];
        snprintf(wayland_fd, sizeof(wayland_fd), "%d", wayland_pair[1]);
        snprintf(wm_fd, sizeof(wm_fd), "%d", wm_pair[1]);
        snprintf(listen_fd, sizeof(listen_fd), "%d", x_listener);
        snprintf(screen, sizeof(screen), ":%u", display);
        if (setenv("WAYLAND_SOCKET", wayland_fd, 1) < 0 ||
            setenv("XDG_RUNTIME_DIR", runtime.directory, 1) < 0) call(60, 126);
        linuxgui::X11Ready rendering = {};
        rendering.flags = request_glx ? linuxgui::x11_ready_virgl : 0U;
        if (!linuxgui::x11_render_environment(rendering)) call(60, 126);
        char log[128]; snprintf(log, sizeof(log), "%s/xwayland-%u.log", runtime.directory, parent);
        long fd = call(2, uint64_t(log), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) { call(33, fd, 1); call(33, fd, 2); if (fd > 2) close_fd(nullptr, int(fd)); }
        // This OS has no setitimer yet. Upstream's clock-based scheduling
        // mode avoids a failed SIGALRM timer on every dispatch iteration.
        const char *software_args[] = {"/usr/bin/Xwayland", screen, "-rootless", "-shm", "-noreset", "-dumbSched",
            "-nolisten", "tcp", "-wm", wm_fd, "-listenfd", listen_fd, "-auth", authority_path, nullptr};
        const char *glx_args[] = {"/usr/bin/Xwayland", screen, "-rootless", "-noreset", "-dumbSched",
            "-nolisten", "tcp", "-wm", wm_fd, "-listenfd", listen_fd, "-auth", authority_path, nullptr};
        const char **args = request_glx ? glx_args : software_args;
        call(59, uint64_t(args[0]), uint64_t(args), uint64_t(environ));
        call(60, 127);
        return 127;
    }
    close_fd(nullptr, wayland_pair[1]); close_fd(nullptr, wm_pair[1]);
    if (child_pid < 0)
    { close_fd(nullptr, wayland_pair[0]); close_fd(nullptr, wm_pair[0]); return 1; }
    Client &client = clients[0];
    client.fd = wayland_pair[0]; wm_client.fd = wm_pair[0];
    call(72, client.fd, 4, 00004000); call(72, wm_client.fd, 4, 00004000);
    client.keymap_fd = create_keymap();
    UINT32 width = 1280, height = 720; xapi_CaptureScreen(nullptr, 0, &width, &height);
    auto publish = trace_geometry ? present : wayland_present;
    xjwayland::Backend backend = {&client, emit, map, unmap, close_fd, publish, hide, title, milliseconds,
        width, height, emit_fd, seat_ready, client.keymap_fd, keymap_size, window_action,
        request_glx ? &native_dmabuf::backend : nullptr};
    client.session = xjwayland::create(backend);
    if (!enable_native_pointer(client)) return 1;
    if (request_glx && !xjwayland::enable_render_node(client.session, "/dev/dri/renderD128")) return 1;
    serial(request_glx ? "X11_RENDER_MODE=glamor-prime\n" : "X11_RENDER_MODE=shm\n");
    x11_manager = xjx11::create({&wm_client, emit, x11_window, x11_window_action,
                                 x11_pointer_drag, trace_geometry ? trace_x11_geometry : nullptr});
    if (!client.session || !x11_manager || !enable_native_fullscreen(x11_manager) ||
        !xjx11::enable_text_input(x11_manager, x11_text_context)) return 1;
    uint32_t started = milliseconds(nullptr);
    bool announced = false, readiness_sent = false;
    struct Waiter { int fd; unsigned offset; uint32_t started; } waiters[16];
    for (auto &waiter : waiters) waiter = {-1, 0, 0};
    linuxgui::X11Ready ready = {linuxgui::x11_ready_magic, display, parent,
                               request_glx ? linuxgui::x11_ready_virgl : 0U};
    bool healthy = true;
    native_wayland::DispatchBudget dispatch_budget;
    while (healthy)
    {
        int status = 0;
        if (call(61, child_pid, uint64_t(&status), 1, 0) == child_pid) { child_pid = -1; break; }
        dispatch_native_events();
        if (!client.session || !receive(client) || !flush(client) || !flush(wm_client)) break;
        uint8_t bytes[8192];
        long got = call(0, wm_client.fd, uint64_t(bytes), sizeof(bytes));
        if (got == 0 || (got < 0 && got != -11 && got != -4)) break;
        if (got > 0 && !xjx11::feed(x11_manager, bytes, size_t(got))) break;
        if (!xjx11::synchronize(x11_manager) || !flush(wm_client) || !flush(client)) break;
        uint32_t now = milliseconds(nullptr);
        if (xjx11::ready(x11_manager))
        {
            if (!announced) { serial("X11_NATIVE_READY\n"); announced = true; }
            int fd = int(call(288, control_listener, 0, 0, 00004000 | 02000000));
            if (fd >= 0)
            {
                struct { int pid; uint32_t uid, gid; } credentials = {};
                uint32_t length = sizeof(credentials);
                bool owned = call(55, fd, 1, 17, uint64_t(&credentials), uint64_t(&length)) == 0 &&
                             length == sizeof(credentials) && credentials.uid == runtime.uid;
                for (auto &waiter : waiters)
                    if (owned && waiter.fd < 0) { waiter = {fd, 0, now}; fd = -1; break; }
                if (fd >= 0) close_fd(nullptr, fd);
            }
            for (auto &waiter : waiters)
            {
                if (waiter.fd < 0) continue;
                long sent = call(44, waiter.fd, uint64_t(reinterpret_cast<char *>(&ready) + waiter.offset),
                                 sizeof(ready) - waiter.offset, 0x4040);
                if (sent > 0) waiter.offset += unsigned(sent);
                if (waiter.offset == sizeof(ready)) readiness_sent = true;
                if ((sent <= 0 && sent != -11 && sent != -4) || waiter.offset == sizeof(ready) ||
                    now - waiter.started > 1000)
                { close_fd(nullptr, waiter.fd); waiter.fd = -1; }
            }
        }
        else if (now - started > linuxgui::x11_server_startup_timeout_ms) break;
        // Keep startup scheduling through the first complete readiness reply.
        // After that, the timeout still services native callbacks without an fd.
        int activity = -1;
        if (client.pending == xjwayland::FeedResult::Buffered)
            activity = 1;
        else if (readiness_sent)
            activity = wait_x11_activity(client, wm_client, control_listener);
        // Once clients can connect, yield at the same busy boundary as
        // Wayland. Keep the timer for startup and failed polls.
        if (dispatch_budget.should_sleep(activity > 0) && activity != 0)
            xapi_Sleep(readiness_sent && activity > 0 ? 0 : x11_wait_ms);
    }
    serial("X11_NATIVE_END "); serial(xjx11::error(x11_manager)); serial("\n");
    if (client.session)
    {
        xjwayland::RequestInfo request = xjwayland::last_request(client.session);
        char message[320];
        snprintf(message, sizeof(message), "X11_WAYLAND_END interface=%s object=%u opcode=%u args=%u,%u,%u,%u error=%s\n",
                 request.interface ? request.interface : "none", request.object, request.opcode,
                 request.arguments[0], request.arguments[1], request.arguments[2], request.arguments[3],
                 xjwayland::last_error(client.session));
        serial(message);
    }
    for (auto &waiter : waiters) if (waiter.fd >= 0) close_fd(nullptr, waiter.fd);
    xjx11::destroy(x11_manager); x11_manager = nullptr;
    retire(client); wm_client.output.reset(transport(&wm_client)); close_fd(nullptr, wm_client.fd);
    return 1;
}
}

extern "C" int main(int argc, char **argv, char **)
{
    const char *geometry = getenv("XJ380_TRACE_X11_GEOMETRY");
    trace_geometry = geometry && !strcmp(geometry, "1");
    const char *trace = getenv("XJ380_TRACE_NATIVE_INPUT");
    native_input_trace = trace && !strcmp(trace, "1");
    if (argc > 1 && argv[argc - 1] && !strcmp(argv[argc - 1], "--trace-native-input"))
    {
        native_input_trace = true;
        --argc;
    }
    x11render::Request request;
    if (!x11render::parse(argc, argv, request)) return 2;
    struct Host
    {
        bool readable(const char *path) { return access(path, R_OK) == 0; }
        int open_render() { return native_dmabuf::open_render(); }
        int64_t ioctl(int fd, uint32_t number, void *value)
        { return call(SYS_IOCTL, fd, number, uint64_t(value)); }
        void close(int fd) { close_fd(nullptr, fd); }
        void sleep(unsigned duration) { xapi_Sleep(duration); }
    } host;
    x11render::Mode mode = x11render::select(request, host);
    if (mode == x11render::Mode::Unavailable)
    {
        serial("X11_RENDER_UNAVAILABLE profile-or-virtio-render-node-or-image-query\n");
        return 1;
    }
    request_glx = mode == x11render::Mode::Virgl;
    for (auto &client : clients) client.fd = client.keymap_fd = -1;
    wm_client.fd = wm_client.keymap_fd = -1;
    linuxgui::Runtime runtime(uint32_t(call(102)));
    if (runtime.prepare() < 0 || !load_keymap()) return 1;
    call(95, 0077);
    snprintf(control_path, sizeof(control_path), "%s/x11-control", runtime.directory);
    control_listener = bind_listener(control_path, true);
    if (control_listener < 0) return 1; // Another launcher owns it; never unlink its endpoint.
    snprintf(authority_path, sizeof(authority_path), "%s/xauth-%u", runtime.directory, unsigned(call(39)));
    // The public X11 pathname follows Xlib's standard discovery convention.
    // Each socket is private to its UID and still requires a random cookie.
    call(95, 0); long made = call(83, uint64_t("/tmp/.X11-unix"), 01777); call(95, 0077);
    struct stat directory = {};
    bool valid = (made == 0 || made == -17) && call(6, uint64_t("/tmp/.X11-unix"), uint64_t(&directory)) == 0 &&
                 (directory.st_mode & 0170000) == 0040000 && (directory.st_mode & 01777) == 01777;
    int result = 1; bool authority_owned = false;
    if (valid)
    {
        for (unsigned display = 100; display <= 999; ++display)
        {
            snprintf(display_path, sizeof(display_path), "/tmp/.X11-unix/X%u", display);
            x_listener = bind_listener(display_path, false);
            if (x_listener == -98) continue;
            if (x_listener < 0) break;
            authority_owned = make_authority(display);
            if (authority_owned) result = run_server(runtime, display);
            close_fd(nullptr, x_listener); call(87, uint64_t(display_path));
            break;
        }
    }
    if (child_pid > 0)
    {
        // Only our own supervised child, never a reused display service.
        call(62, child_pid, 15);
        for (unsigned attempt = 0; attempt < 100; ++attempt)
        {
            int status = 0;
            long collected = call(61, child_pid, uint64_t(&status), 1, 0);
            if (collected == child_pid || collected == -10) { child_pid = -1; break; }
            xapi_Sleep(10);
        }
        if (child_pid > 0) call(62, child_pid, 9);
    }
    if (authority_owned) call(87, uint64_t(authority_path));
    close_fd(nullptr, control_listener); call(87, uint64_t(control_path));
    return result;
}
