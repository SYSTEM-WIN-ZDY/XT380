// SPDX-License-Identifier: Apache-2.0
// Opt-in, x86-64 guest diagnostic for successful VirtIO GPU execbuffer calls.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#ifdef XJ380_RENDER_THREAD_TRACE
#include <poll.h>
#include <signal.h>
#endif
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <virtgpu_drm.h>
#ifdef XJ380_MESA_CLIENT_TIMING
#include "mesa_wayland_client_timing.h"
#endif

#if !defined(__x86_64__) || !defined(__GLIBC__)
#error This interposer uses the Linux x86-64 glibc ioctl argument ABI.
#endif

enum { max_samples = 65536 };
struct Sample
{
    uint64_t start_ns, end_ns, realtime_ns;
    uint32_t bytes, tid, flags, reserved;
};
struct Header
{
    char magic[8];
    uint32_t count, dropped, pid, sample_bytes;
};
_Static_assert(sizeof(struct Sample) == 40 && sizeof(struct Header) == 24, "timeline layout");

static struct Sample samples[max_samples];
static _Atomic unsigned char finished[max_samples];
static _Atomic uint32_t used;
static int (*real_ioctl)(int, unsigned long, ...);
static const char *out_path;
static pid_t owner;
static __thread uint32_t tid;

#ifdef XJ380_MESA_CLIENT_TIMING
enum { max_client_events = 131072 };
struct ClientEvent
{
    uint64_t ns;
    uint32_t tid, event, surface, callback, value, reserved;
};
_Static_assert(sizeof(struct ClientEvent) == 32, "Mesa Wayland event layout");

static struct ClientEvent client_events[max_client_events];
static _Atomic unsigned char client_finished[max_client_events];
static _Atomic uint32_t client_used;
static const char *client_path;
#endif

#ifdef XJ380_RENDER_THREAD_TRACE
enum RenderPhase
{
    render_exec = 1, render_drm, render_wayland_dispatch, render_wayland_roundtrip, render_poll,
};

struct RenderSpan
{
    uint64_t start_ns, end_ns, cpu_start_ns, cpu_end_ns, detail;
    uint64_t start_tsc, end_tsc;
    uint32_t tid, phase;
    int32_t result, error;
};
_Static_assert(sizeof(struct RenderSpan) == 72, "render timeline layout");

static struct RenderSpan spans[max_samples];
static _Atomic unsigned char span_finished[max_samples];
static _Atomic uint32_t spans_used;
static const char *render_path;
static __thread int render_thread;
static __thread int thread_cpu_clock_unavailable;
static __thread uint64_t short_wait_ticks;
static int (*real_poll)(struct pollfd *, nfds_t, int);
static int (*real_ppoll)(struct pollfd *, nfds_t, const struct timespec *, const sigset_t *);
#endif

static uint64_t clock_ns(clockid_t clock)
{
    struct timespec value;
    if (clock_gettime(clock, &value)) return 0;
    return (uint64_t)value.tv_sec * 1000000000ULL + (uint64_t)value.tv_nsec;
}

__attribute__((constructor)) static void init(void)
{
    const int saved = errno;
    real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    out_path = getenv("XJ380_VIRGL_SUBMIT_TIMELINE");
    owner = getpid();
#ifdef XJ380_MESA_CLIENT_TIMING
    client_path = getenv("XJ380_MESA_CLIENT_TIMELINE");
#endif
#ifdef XJ380_RENDER_THREAD_TRACE
    render_path = getenv("XJ380_RENDER_THREAD_TIMELINE");
    real_poll = dlsym(RTLD_NEXT, "poll");
    real_ppoll = dlsym(RTLD_NEXT, "ppoll");
#endif
    errno = saved;
}

static int write_data(int fd, const void *data, size_t bytes)
{
    const unsigned char *read_at = data;
    while (bytes)
    {
        ssize_t written = write(fd, read_at, bytes);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return -1;
        read_at += written;
        bytes -= (size_t)written;
    }
    return 0;
}

static int all_complete(const _Atomic unsigned char *marks, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
        if (!atomic_load_explicit(&marks[i], memory_order_acquire)) return 0;
    return 1;
}

static void save_timeline(const char *path, const char *magic, const void *records, uint32_t record_bytes,
                          const _Atomic unsigned char *marks, uint32_t total, uint32_t capacity)
{
    const uint32_t count = total > capacity ? capacity : total;
    if (path && count && all_complete(marks, count))
    {
        struct Header header = {{0}, count, total - count, (uint32_t)owner, record_bytes};
        memcpy(header.magic, magic, sizeof(header.magic));
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd >= 0)
        {
            int ok = write_data(fd, &header, sizeof(header)) == 0 &&
                     write_data(fd, records, (size_t)count * record_bytes) == 0;
            if (close(fd) || !ok) unlink(path);
        }
    }
}

__attribute__((destructor)) static void save(void)
{
    const int saved = errno;
    if (owner == getpid())
    {
        save_timeline(out_path, "XJ3VSUB2", samples, sizeof(*samples), finished,
                      atomic_load_explicit(&used, memory_order_acquire), max_samples);
#ifdef XJ380_RENDER_THREAD_TRACE
        save_timeline(render_path, "XJ3VREN2", spans, sizeof(*spans), span_finished,
                      atomic_load_explicit(&spans_used, memory_order_acquire), max_samples);
#endif
#ifdef XJ380_MESA_CLIENT_TIMING
        save_timeline(client_path, "XJ3MWCL1", client_events, sizeof(*client_events), client_finished,
                      atomic_load_explicit(&client_used, memory_order_acquire), max_client_events);
#endif
    }
    errno = saved;
}

#ifdef XJ380_MESA_CLIENT_TIMING
// Called by the privately rebuilt Mesa EGL vendor library. The callback
// serial in a sync done event is supplied by the Wayland service.
void xj380_mesa_wayland_note(uint32_t event, uint32_t surface, uint32_t callback, uint32_t value)
{
    if (!client_path) return;
    const int saved = errno;
    const uint64_t ns = clock_ns(CLOCK_MONOTONIC);
    if (owner == getpid())
    {
        if (!tid) tid = (uint32_t)syscall(SYS_gettid);
        uint32_t index = atomic_fetch_add_explicit(&client_used, 1, memory_order_relaxed);
        if (index < max_client_events)
        {
            client_events[index] = (struct ClientEvent){ns, tid, event, surface, callback, value, 0};
            atomic_store_explicit(&client_finished[index], 1, memory_order_release);
        }
    }
    errno = saved;
}
#endif

#ifdef XJ380_RENDER_THREAD_TRACE
static uint64_t thread_cpu_ns(void)
{
    if (thread_cpu_clock_unavailable) return 0;
    struct timespec value;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value))
    {
        if (errno == EINVAL || errno == ENOSYS) thread_cpu_clock_unavailable = 1;
        return 0;
    }
    return (uint64_t)value.tv_sec * 1000000000ULL + (uint64_t)value.tv_nsec;
}

static uint64_t read_tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return (uint64_t)hi << 32 | lo;
}

static struct RenderSpan start_span(enum RenderPhase phase, uint64_t detail, int enabled)
{
    struct RenderSpan span = {0};
    if (enabled)
    {
        span.tid = tid;
        span.phase = phase;
        span.detail = detail;
        if (phase == render_exec) span.start_ns = clock_ns(CLOCK_MONOTONIC);
        span.start_tsc = read_tsc();
        if (phase == render_exec) span.cpu_start_ns = thread_cpu_ns();
    }
    return span;
}

static void finish_span(struct RenderSpan span, int result, int error)
{
    if (!span.phase) return;
    if (span.phase == render_exec)
        span.end_ns = clock_ns(CLOCK_MONOTONIC);
    span.end_tsc = read_tsc();
    if (span.phase == render_exec)
    {
        span.cpu_end_ns = thread_cpu_ns();
        // Use the guest clock once to express the 250 us retention cutoff.
        // The parser maps retained wait intervals using nearby exec anchors.
        if (!short_wait_ticks && span.end_ns - span.start_ns >= 1000000 && span.end_tsc > span.start_tsc)
            short_wait_ticks = (span.end_tsc - span.start_tsc) * 250000 / (span.end_ns - span.start_ns);
    }
    else if ((span.phase == render_drm || span.phase == render_poll) && span.end_tsc >= span.start_tsc &&
             span.end_tsc - span.start_tsc < short_wait_ticks)
        return;
    if (owner != getpid()) return;
    span.result = result;
    span.error = error;
    const uint32_t index = atomic_fetch_add_explicit(&spans_used, 1, memory_order_relaxed);
    if (index < max_samples)
    {
        spans[index] = span;
        atomic_store_explicit(&span_finished[index], 1, memory_order_release);
    }
}

int poll(struct pollfd *fds, nfds_t count, int timeout)
{
    if (!real_poll) return (int)syscall(SYS_poll, fds, count, timeout);
    const int original = errno;
    struct RenderSpan span = start_span(render_poll, count, render_thread);
    errno = original;
    int result = real_poll(fds, count, timeout);
    const int saved = errno;
    finish_span(span, result, result < 0 ? saved : 0);
    errno = saved;
    return result;
}

int ppoll(struct pollfd *fds, nfds_t count, const struct timespec *timeout, const sigset_t *mask)
{
    if (!real_ppoll)
    {
        struct timespec copy;
        if (timeout) copy = *timeout;
        return (int)syscall(SYS_ppoll, fds, count, timeout ? &copy : NULL, mask, sizeof(uint64_t));
    }
    const int original = errno;
    struct RenderSpan span = start_span(render_poll, count, render_thread);
    errno = original;
    int result = real_ppoll(fds, count, timeout, mask);
    const int saved = errno;
    finish_span(span, result, result < 0 ? saved : 0);
    errno = saved;
    return result;
}

struct wl_display;
struct wl_event_queue;

static void *resolve_wayland(const char *name, void **library)
{
    void *symbol = dlsym(RTLD_NEXT, name);
    if (symbol) return symbol;
    // Mesa can load this dependency in a local ELF lookup scope.
    *library = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_NOLOAD);
    return *library ? dlsym(*library, name) : NULL;
}

int wl_display_dispatch_queue_timeout(struct wl_display *display, struct wl_event_queue *queue,
                                      const struct timespec *timeout)
{
    typedef int (*Dispatch)(struct wl_display *, struct wl_event_queue *, const struct timespec *);
    const int original = errno;
    void *library = NULL;
    Dispatch dispatch = (Dispatch)resolve_wayland("wl_display_dispatch_queue_timeout", &library);
    if (!dispatch)
    {
        if (library) dlclose(library);
        errno = ENOSYS;
        return -1;
    }
    struct RenderSpan span = start_span(render_wayland_dispatch, 0, render_thread);
    errno = original;
    int result = dispatch(display, queue, timeout);
    const int saved = errno;
    finish_span(span, result, result < 0 ? saved : 0);
    if (library) dlclose(library);
    errno = saved;
    return result;
}

int wl_display_roundtrip_queue(struct wl_display *display, struct wl_event_queue *queue)
{
    typedef int (*Roundtrip)(struct wl_display *, struct wl_event_queue *);
    const int original = errno;
    void *library = NULL;
    Roundtrip roundtrip = (Roundtrip)resolve_wayland("wl_display_roundtrip_queue", &library);
    if (!roundtrip)
    {
        if (library) dlclose(library);
        errno = ENOSYS;
        return -1;
    }
    struct RenderSpan span = start_span(render_wayland_roundtrip, 0, render_thread);
    errno = original;
    int result = roundtrip(display, queue);
    const int saved = errno;
    finish_span(span, result, result < 0 ? saved : 0);
    if (library) dlclose(library);
    errno = saved;
    return result;
}
#endif

int ioctl(int fd, unsigned long request, ...)
{
    va_list args;
    va_start(args, request);
    void *argument = va_arg(args, void *);
    va_end(args);
    if (!real_ioctl) return (int)syscall(SYS_ioctl, fd, request, argument);
    const int exec = request == DRM_IOCTL_VIRTGPU_EXECBUFFER || request == _IOC(_IOC_READ | _IOC_WRITE, 'd', 0x42, 32);
    const int submit = exec && out_path;
#ifdef XJ380_RENDER_THREAD_TRACE
    const int scope = render_path && (exec || (render_thread && _IOC_TYPE(request) == 'd'));
    if (!submit && !scope) return real_ioctl(fd, request, argument);
#else
    if (!submit) return real_ioctl(fd, request, argument);
#endif

    int saved = errno;
    if (!tid) tid = (uint32_t)syscall(SYS_gettid);
    const uint64_t realtime = submit ? clock_ns(CLOCK_REALTIME) : 0;
    const uint64_t start = submit ? clock_ns(CLOCK_MONOTONIC) : 0;
#ifdef XJ380_RENDER_THREAD_TRACE
    struct RenderSpan span = start_span(exec ? render_exec : render_drm, request, scope);
#endif
    errno = saved;
    int result = real_ioctl(fd, request, argument);
    saved = errno;
    const uint64_t end = submit ? clock_ns(CLOCK_MONOTONIC) : 0;
#ifdef XJ380_RENDER_THREAD_TRACE
    if (scope && exec && !result) render_thread = 1;
    finish_span(span, result, result < 0 ? saved : 0);
#endif
    if (submit && !result && owner == getpid())
    {
        // The flags and size fields begin both supported execbuffer ABIs.
        // Read both fields after the kernel accepts the caller's argument.
        uint32_t fields[2];
        memcpy(fields, argument, sizeof(fields));
        uint32_t index = atomic_fetch_add_explicit(&used, 1, memory_order_relaxed);
        if (index < max_samples)
        {
            samples[index] = (struct Sample){start, end, realtime, fields[1], tid, fields[0], 0};
            atomic_store_explicit(&finished[index], 1, memory_order_release);
        }
    }
    errno = saved;
    return result;
}
