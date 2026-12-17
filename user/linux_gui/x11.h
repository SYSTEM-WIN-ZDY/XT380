// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "runtime.h"
#include <stdlib.h>

namespace linuxgui
{
// Preserve the original 12-byte prefix for clients from older images. New
// readers accept that prefix only at EOF, never a truncated flags trailer.
struct X11Ready { uint32_t magic, display, pid, flags; };
constexpr uint32_t x11_ready_magic = 0x58313101;
constexpr uint32_t x11_ready_virgl = 1U;
constexpr unsigned x11_server_startup_timeout_ms = 30000;
constexpr unsigned x11_startup_poll_interval_ms = 50;
constexpr unsigned x11_startup_grace_ms = 5000;
constexpr unsigned x11_client_startup_timeout_ms =
    x11_server_startup_timeout_ms + x11_startup_grace_ms;
static_assert(sizeof(X11Ready) == 16, "X11 readiness wire layout");
static_assert(__builtin_offsetof(X11Ready, flags) == 12, "Preserve the original readiness prefix");
static_assert(x11_client_startup_timeout_ms > x11_server_startup_timeout_ms,
              "The X11 client must allow the server's complete startup window");

template <typename Probe, typename Reap, typename Sleep>
long wait_for_x11_startup(Probe probe, Reap reap, Sleep sleep)
{
    unsigned elapsed_ms = 0;
    for (;;)
    {
        long available = probe();
        if (!available || available == -13 || elapsed_ms >= x11_client_startup_timeout_ms) return available;
        reap();
        sleep(x11_startup_poll_interval_ms);
        elapsed_ms += x11_startup_poll_interval_ms;
    }
}

inline bool x11_render_environment(const X11Ready &ready)
{
    if (ready.flags & ~x11_ready_virgl) return false;
    if (ready.flags & x11_ready_virgl)
        return setenv("GALLIUM_DRIVER", "virgl", 1) == 0 &&
               setenv("MESA_LOADER_DRIVER_OVERRIDE", "virtio_gpu", 1) == 0 &&
               setenv("LIBGL_DRIVERS_PATH", "/usr/lib/dri", 1) == 0;
    return unsetenv("GALLIUM_DRIVER") == 0 && unsetenv("MESA_LOADER_DRIVER_OVERRIDE") == 0 &&
           unsetenv("LIBGL_DRIVERS_PATH") == 0;
}

// A connection can be queued before Xwayland is ready to accept it. Keep
// that connection and any reply bytes across the launcher's bounded retries.
class X11StartupProbe
{
public:
    X11StartupProbe() = default;
    X11StartupProbe(const X11StartupProbe &) = delete;
    X11StartupProbe &operator=(const X11StartupProbe &) = delete;
    ~X11StartupProbe() { reset(); }

    long check(const Runtime &runtime, X11Ready &result)
    {
        result = {};
        if (fd_ < 0)
        {
            const long status = open(runtime);
            if (status) return status;
        }
        for (unsigned attempt = 0; attempt < 32; ++attempt)
        {
            struct { int fd; int16_t events, revents; } pending = {fd_, 1, 0};
            const long ready = call(7, uint64_t(&pending), 1, 20);
            if (ready == -4) continue;
            if (!ready) return -11;
            if (ready < 0)
            {
                reset();
                return ready;
            }
            const long got = call(0, fd_, uint64_t(reinterpret_cast<char *>(&reply_) + received_),
                                  sizeof(reply_) - received_);
            if (got == -4 || got == -11) continue;
            if (got == 0 && received_ == __builtin_offsetof(X11Ready, flags)) return finish(result);
            if (got <= 0)
            {
                reset();
                return got ? got : -11;
            }
            received_ += size_t(got);
            if (received_ == sizeof(reply_)) return finish(result);
        }
        return -11;
    }

private:
    int fd_ = -1;
    uint32_t peer_pid_ = 0;
    size_t received_ = 0;
    X11Ready reply_ = {};

    long open(const Runtime &runtime)
    {
        struct { uint16_t family; char path[108]; } address = {1, {0}};
        int count = snprintf(address.path, sizeof(address.path), "%s/x11-control", runtime.directory);
        if (count < 0 || size_t(count) >= sizeof(address.path)) return -36;
        const long fd = call(41, 1, 1 | 00004000 | 02000000, 0);
        if (fd < 0) return fd;
        long status = call(42, fd, uint64_t(&address), 2 + size_t(count) + 1);
        if (status == -115)
        {
            struct { int fd; int16_t events, revents; } pending = {int(fd), 4, 0};
            const long ready = call(7, uint64_t(&pending), 1, 20);
            int error = 0;
            uint32_t bytes = sizeof(error);
            status = ready > 0 ? call(55, fd, 1, 4, uint64_t(&error), uint64_t(&bytes)) : -11;
            if (!status && (bytes != sizeof(error) || error)) status = error ? -error : -5;
        }
        struct { int pid; uint32_t uid, gid; } peer = {};
        uint32_t size = sizeof(peer);
        if (!status)
        {
            status = call(55, fd, 1, 17, uint64_t(&peer), uint64_t(&size));
            if (!status && (size != sizeof(peer) || peer.uid != runtime.uid || peer.pid <= 0)) status = -13;
        }
        if (status)
        {
            call(3, fd);
            return status;
        }
        fd_ = int(fd);
        peer_pid_ = uint32_t(peer.pid);
        return 0;
    }

    long finish(X11Ready &result)
    {
        const bool valid = reply_.magic == x11_ready_magic && reply_.pid == peer_pid_ &&
                           reply_.display >= 100 && reply_.display <= 999 && !(reply_.flags & ~x11_ready_virgl);
        if (valid) result = reply_;
        reset();
        return valid ? 0 : -13;
    }

    void reset()
    {
        if (fd_ >= 0) call(3, fd_);
        fd_ = -1;
        peer_pid_ = 0;
        received_ = 0;
        reply_ = {};
    }
};

inline long x11_probe(const Runtime &runtime, X11Ready &result)
{
    X11StartupProbe probe;
    return probe.check(runtime, result);
}
}
