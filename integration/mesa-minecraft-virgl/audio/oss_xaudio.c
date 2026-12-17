// SPDX-License-Identifier: Apache-2.0
// Playback OSS ABI adapter for the Linux OpenAL library in the Minecraft profile.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <xaudio.h>

// Linux x86-64 userspace ioctl layouts used by the OpenAL OSS backend.
struct PlaybackSpace
{
    int fragments, total_fragments, fragment_bytes, available_bytes;
};

#define PCM_RESET       _IO('P', 0)
#define PCM_SPEED       _IOWR('P', 2, int)
#define PCM_FORMAT      _IOWR('P', 5, int)
#define PCM_CHANNELS    _IOWR('P', 6, int)
#define PCM_FRAGMENT    _IOWR('P', 10, int)
#define PCM_OUTPUTSPACE _IOR('P', 12, struct PlaybackSpace)
#define PCM_NONBLOCK    _IO('P', 14)
#define PCM_S16_LE      0x10

struct Endpoint
{
    struct Endpoint *next;
    pthread_mutex_t lock;
    unsigned references;
    int fd, closed;
    unsigned rate, channels, fragment_shift, fragments;
    XAudioDeviceInfo device;
    XAudioHandle stream;
};

static pthread_mutex_t registry = PTHREAD_MUTEX_INITIALIZER;
static struct Endpoint *endpoints;
static pthread_once_t resolve_once = PTHREAD_ONCE_INIT;
static int (*libc_open)(const char *, int, ...);
static int (*libc_close)(int);
static int (*libc_ioctl)(int, unsigned long, ...);
static ssize_t (*libc_write)(int, const void *, size_t);
static int (*libc_poll)(struct pollfd *, nfds_t, int);

static void resolve_libc(void)
{
    libc_open = dlsym(RTLD_NEXT, "open");
    libc_close = dlsym(RTLD_NEXT, "close");
    libc_ioctl = dlsym(RTLD_NEXT, "ioctl");
    libc_write = dlsym(RTLD_NEXT, "write");
    libc_poll = dlsym(RTLD_NEXT, "poll");
}

static int failure(int error)
{
    errno = error;
    return -1;
}

static long audio(unsigned op, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
{
    return syscall(XAPI_AUDIO, (unsigned long)op, a, b, c, d);
}

static struct Endpoint *acquire(int fd)
{
    pthread_mutex_lock(&registry);
    struct Endpoint *endpoint = endpoints;
    while (endpoint && endpoint->fd != fd) endpoint = endpoint->next;
    if (endpoint) ++endpoint->references;
    pthread_mutex_unlock(&registry);
    return endpoint;
}

static void release(struct Endpoint *endpoint)
{
    pthread_mutex_lock(&registry);
    int destroy = --endpoint->references == 0;
    pthread_mutex_unlock(&registry);
    if (destroy)
    {
        pthread_mutex_destroy(&endpoint->lock);
        free(endpoint);
    }
}

int open(const char *path, int flags, ...)
{
    pthread_once(&resolve_once, resolve_libc);
    if (!libc_open || !libc_close) return failure(ENOSYS);
    if (strcmp(path, "/dev/dsp") || (flags & O_PATH))
    {
        if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE)
        {
            va_list args;
            va_start(args, flags);
            mode_t mode = va_arg(args, mode_t);
            va_end(args);
            return libc_open(path, flags, mode);
        }
        return libc_open(path, flags);
    }
    if ((flags & O_ACCMODE) == O_RDONLY) return failure(EOPNOTSUPP);

    XAudioDeviceInfo info = {.size = sizeof(info), .version = XAUDIO_ABI_VERSION};
    if (audio(XAUDIO_OP_DEVICE, 0, (uintptr_t)&info, 0, 0) < 0) return -1;
    if (!(info.directions & XAUDIO_PLAYBACK) || info.format != XAUDIO_S16_LE ||
        info.max_buffer_frames < 256 || info.max_buffer_frames > XAUDIO_MAX_BUFFER_FRAMES)
        return failure(ENODEV);
    struct Endpoint *endpoint = calloc(1, sizeof(*endpoint));
    if (!endpoint) return -1;
    int error = pthread_mutex_init(&endpoint->lock, NULL);
    if (error)
    {
        free(endpoint);
        return failure(error);
    }
    int fd = libc_open("/dev/null", O_WRONLY | (flags & (O_CLOEXEC | O_NONBLOCK)));
    if (fd < 0)
    {
        error = errno;
        pthread_mutex_destroy(&endpoint->lock);
        free(endpoint);
        return failure(error);
    }
    endpoint->fd = fd;
    endpoint->device = info;
    endpoint->rate = info.native_rate;
    endpoint->channels = 2;
    endpoint->fragment_shift = 11;
    endpoint->fragments = 8;
    endpoint->references = 1;
    pthread_mutex_lock(&registry);
    endpoint->next = endpoints;
    endpoints = endpoint;
    pthread_mutex_unlock(&registry);
    return fd;
}

int close(int fd)
{
    pthread_once(&resolve_once, resolve_libc);
    if (!libc_close) return failure(ENOSYS);
    pthread_mutex_lock(&registry);
    struct Endpoint **link = &endpoints;
    while (*link && (*link)->fd != fd) link = &(*link)->next;
    struct Endpoint *endpoint = *link;
    if (endpoint) *link = endpoint->next;
    pthread_mutex_unlock(&registry);
    if (!endpoint) return libc_close(fd);

    pthread_mutex_lock(&endpoint->lock);
    endpoint->closed = 1;
    XAudioHandle stream = endpoint->stream;
    endpoint->stream = 0;
    pthread_mutex_unlock(&endpoint->lock);
    if (stream) audio(XAUDIO_OP_CLOSE, stream, 0, 0, 0);
    release(endpoint);
    return libc_close(fd);
}

static unsigned buffer_frames(const struct Endpoint *endpoint)
{
    unsigned frames = (endpoint->fragments << endpoint->fragment_shift) / (endpoint->channels * 2U);
    if (frames < 256) frames = 256;
    unsigned limit = endpoint->device.max_buffer_frames;
    return frames < limit ? frames : limit;
}

static int start_stream(struct Endpoint *endpoint)
{
    unsigned available = buffer_frames(endpoint);
    unsigned period = (1U << endpoint->fragment_shift) / (endpoint->channels * 2U);
    XAudioDesc desc = {
        .size = sizeof(desc), .version = XAUDIO_ABI_VERSION, .direction = XAUDIO_PLAYBACK,
        .format = XAUDIO_S16_LE, .sample_rate = endpoint->rate, .channels = endpoint->channels,
        .buffer_frames = available, .wakeup_frames = period < available ? period : available,
    };
    if (audio(XAUDIO_OP_OPEN, (uintptr_t)&desc, (uintptr_t)&endpoint->stream, 0, 0) < 0) return -1;
    if (audio(XAUDIO_OP_CONTROL, endpoint->stream, XAUDIO_START, 0, 0) == 0) return 0;
    int error = errno;
    audio(XAUDIO_OP_CLOSE, endpoint->stream, 0, 0, 0);
    endpoint->stream = 0;
    return failure(error);
}

// A lost DMA period permanently faults the old XAudio handle. Only a fresh
// stream can restart the backend. Never replay frames accepted by that handle.
// Called with the endpoint locked, but never hold this lock over Write or Wait.
static int reopen_locked(struct Endpoint *endpoint)
{
    if (audio(XAUDIO_OP_CLOSE, endpoint->stream, 0, 0, 0) < 0) return -1;
    endpoint->stream = 0;
    return start_stream(endpoint);
}

static XAudioHandle recover_stream(struct Endpoint *endpoint, XAudioHandle failed, int error)
{
    pthread_mutex_lock(&endpoint->lock);
    XAudioHandle replacement = 0;
    // A concurrent close or OSS reset must not resurrect the old generation.
    if (endpoint->closed || endpoint->stream != failed) error = EBADF;
    else
    {
        // During a user-buffer copy, a DMA failure can also surface as EINTR.
        // Preserve ordinary signals and never restart a healthy stream.
        XAudioStatus status = {.size = sizeof(status), .version = XAUDIO_ABI_VERSION};
        if (audio(XAUDIO_OP_QUERY, failed, (uintptr_t)&status, 0, 0) < 0) error = errno;
        else if (status.state == XAUDIO_ERROR)
        {
            if (reopen_locked(endpoint) == 0) replacement = endpoint->stream;
            else error = errno;
        }
    }
    pthread_mutex_unlock(&endpoint->lock);
    if (!replacement) errno = error;
    return replacement;
}

ssize_t write(int fd, const void *buffer, size_t bytes)
{
    pthread_once(&resolve_once, resolve_libc);
    if (!libc_write) return failure(ENOSYS);
    struct Endpoint *endpoint = acquire(fd);
    if (!endpoint) return libc_write(fd, buffer, bytes);
    pthread_mutex_lock(&endpoint->lock);
    unsigned frame_bytes = endpoint->channels * 2U;
    ssize_t result = 0;
    if (endpoint->closed) result = failure(EBADF);
    else if (bytes % frame_bytes) result = failure(EINVAL);
    else if (bytes && !endpoint->stream) result = start_stream(endpoint);
    XAudioHandle stream = endpoint->stream;
    int flags = bytes && result == 0 ? fcntl(fd, F_GETFL) : 0;
    pthread_mutex_unlock(&endpoint->lock);
    if (bytes && result == 0)
    {
        size_t frames = bytes / frame_bytes;
        if (frames > UINT32_MAX) frames = UINT32_MAX;
        if (flags < 0) result = -1;
        else
        {
            uintptr_t timeout = (flags & O_NONBLOCK) ? 0 : (uintptr_t)-1;
            long written = audio(XAUDIO_OP_WRITE, stream, (uintptr_t)buffer, frames, timeout);
            if (written < 0 && (errno == EIO || errno == EINTR))
            {
                stream = recover_stream(endpoint, stream, errno);
                if (stream) written = audio(XAUDIO_OP_WRITE, stream, (uintptr_t)buffer, frames, timeout);
            }
            result = written < 0 ? -1 : (ssize_t)written * frame_bytes;
        }
    }
    int error = errno;
    release(endpoint);
    errno = error;
    return result;
}

static int output_space(struct Endpoint *endpoint, struct PlaybackSpace *space)
{
    unsigned capacity = buffer_frames(endpoint);
    unsigned writable = capacity;
    if (endpoint->stream)
    {
        XAudioStatus status = {.size = sizeof(status), .version = XAUDIO_ABI_VERSION};
        if (audio(XAUDIO_OP_QUERY, endpoint->stream, (uintptr_t)&status, 0, 0) < 0) return -1;
        if (status.state == XAUDIO_ERROR)
        {
            if (reopen_locked(endpoint) < 0) return -1;
            if (audio(XAUDIO_OP_QUERY, endpoint->stream, (uintptr_t)&status, 0, 0) < 0) return -1;
            if (status.state == XAUDIO_ERROR) return failure(EIO);
        }
        capacity = status.buffer_frames;
        writable = status.writable_frames;
    }
    unsigned fragment = 1U << endpoint->fragment_shift;
    unsigned frame_bytes = endpoint->channels * 2U;
    *space = (struct PlaybackSpace){writable * frame_bytes / fragment, capacity * frame_bytes / fragment,
                                   fragment, writable * frame_bytes};
    return 0;
}

static unsigned closest_rate(const XAudioDeviceInfo *device, unsigned requested)
{
    unsigned best = device->native_rate;
    unsigned distance = best > requested ? best - requested : requested - best;
    for (unsigned i = 0; i < device->rate_count && i < 8; ++i)
    {
        unsigned rate = device->rates[i];
        unsigned difference = rate > requested ? rate - requested : requested - rate;
        if (difference < distance)
        {
            best = rate;
            distance = difference;
        }
    }
    return best;
}

static int pcm_ioctl(struct Endpoint *endpoint, unsigned long request, uintptr_t argument)
{
    if (endpoint->closed) return failure(EBADF);
    if (request == PCM_RESET)
    {
        XAudioHandle stream = endpoint->stream;
        endpoint->stream = 0;
        return stream ? (int)audio(XAUDIO_OP_CLOSE, stream, 0, 0, 0) : 0;
    }
    if (request == PCM_NONBLOCK)
    {
        int flags = fcntl(endpoint->fd, F_GETFL);
        return flags < 0 ? -1 : fcntl(endpoint->fd, F_SETFL, flags | O_NONBLOCK);
    }
    if (!argument && (request == PCM_SPEED || request == PCM_FORMAT || request == PCM_CHANNELS ||
                      request == PCM_FRAGMENT || request == PCM_OUTPUTSPACE))
        return failure(EFAULT);

    int *value = (int *)argument;
    switch (request)
    {
    case PCM_FORMAT:
        *value = PCM_S16_LE;
        return 0;
    case PCM_CHANNELS:
        if (*value != 1 && *value != 2) return failure(EINVAL);
        if (endpoint->stream && endpoint->channels != (unsigned)*value) return failure(EBUSY);
        endpoint->channels = (unsigned)*value;
        return 0;
    case PCM_SPEED:
        if (*value <= 0) return failure(EINVAL);
        *value = (int)closest_rate(&endpoint->device, (unsigned)*value);
        if (endpoint->stream && endpoint->rate != (unsigned)*value) return failure(EBUSY);
        endpoint->rate = (unsigned)*value;
        return 0;
    case PCM_FRAGMENT: {
        unsigned shift = (unsigned)*value & 0xffffU;
        unsigned count = (unsigned)*value >> 16;
        if (shift < 4 || shift > 15 || count < 2) return failure(EINVAL);
        if (endpoint->stream) return failure(EBUSY);
        while ((1U << shift) > endpoint->device.max_buffer_frames * endpoint->channels)
            --shift;
        endpoint->fragment_shift = shift;
        endpoint->fragments = count;
        count = buffer_frames(endpoint) * endpoint->channels * 2U >> shift;
        *value = (int)((count << 16) | shift);
        return 0;
    }
    case PCM_OUTPUTSPACE:
        return output_space(endpoint, (struct PlaybackSpace *)argument);
    default:
        return failure(ENOTTY);
    }
}

// Receive the x86-64 third argument register directly, including on ordinary
// ioctl calls whose caller passed no variadic argument.
int oss_ioctl(int fd, unsigned long request, uintptr_t argument) __asm__("ioctl");
int oss_ioctl(int fd, unsigned long request, uintptr_t argument)
{
    pthread_once(&resolve_once, resolve_libc);
    if (!libc_ioctl) return failure(ENOSYS);
    struct Endpoint *endpoint = acquire(fd);
    if (!endpoint) return libc_ioctl(fd, request, argument);
    pthread_mutex_lock(&endpoint->lock);
    int result = pcm_ioctl(endpoint, request, argument);
    int error = errno;
    pthread_mutex_unlock(&endpoint->lock);
    release(endpoint);
    errno = error;
    return result;
}

static int poll_endpoint(struct Endpoint *endpoint, struct pollfd *fd, int timeout)
{
    pthread_mutex_lock(&endpoint->lock);
    XAudioHandle stream = endpoint->stream;
    int closed = endpoint->closed;
    pthread_mutex_unlock(&endpoint->lock);
    if (closed) fd->revents = POLLNVAL;
    else if (!stream && (fd->events & POLLOUT)) fd->revents = POLLOUT;
    else if (!stream)
    {
        fd->revents = 0;
        return libc_poll(NULL, 0, timeout);
    }
    else
    {
        XAudioU32 events = 0;
        unsigned mask = XAUDIO_FAILED | XAUDIO_DEVICE_LOST;
        if (fd->events & POLLOUT) mask |= XAUDIO_WRITABLE;
        fd->revents = 0;
        for (unsigned attempt = 0; ; ++attempt)
        {
            if (audio(XAUDIO_OP_WAIT, stream, mask, (uintptr_t)(intptr_t)timeout, (uintptr_t)&events) < 0)
            {
                if (errno == EINTR) return -1;
                if (errno == EAGAIN || errno == ETIMEDOUT) return 0;
                fd->revents = errno == EBADF ? POLLNVAL : POLLERR;
                break;
            }
            if (events & XAUDIO_DEVICE_LOST)
            {
                fd->revents = POLLERR;
                break;
            }
            if (!(events & XAUDIO_FAILED))
            {
                if (events & XAUDIO_WRITABLE) fd->revents = POLLOUT;
                break;
            }
            if (attempt || !(stream = recover_stream(endpoint, stream, EIO)))
            {
                fd->revents = POLLERR;
                break;
            }
            // Check the fresh stream once, without extending the old deadline.
            timeout = 0;
        }
    }
    return fd->revents != 0;
}

static int64_t monotonic_ms(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time)) return -1;
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

int poll(struct pollfd *fds, nfds_t count, int timeout)
{
    pthread_once(&resolve_once, resolve_libc);
    if (!libc_poll) return failure(ENOSYS);
    if (!count || !fds) return libc_poll(fds, count, timeout);

    nfds_t first = 0;
    struct Endpoint *endpoint = NULL;
    while (first < count && !(endpoint = acquire(fds[first].fd))) ++first;
    if (!endpoint) return libc_poll(fds, count, timeout);
    if (count == 1)
    {
        int result = poll_endpoint(endpoint, fds, timeout);
        release(endpoint);
        return result;
    }
    release(endpoint);

    struct pollfd *ordinary = calloc(count, sizeof(*ordinary));
    if (!ordinary) return -1;
    int64_t deadline = timeout > 0 ? monotonic_ms() : 0;
    int result = 0;
    if (deadline < 0) result = -1;
    else deadline += timeout;
    while (result == 0)
    {
        for (nfds_t i = 0; i < count; ++i)
        {
            ordinary[i] = fds[i];
            struct Endpoint *item = acquire(fds[i].fd);
            if (!item) continue;
            ordinary[i].fd = -1;
            int ready = poll_endpoint(item, &fds[i], 0);
            release(item);
            if (ready < 0)
            {
                result = -1;
                break;
            }
            result += ready;
        }
        if (result < 0) break;
        int polled = libc_poll(ordinary, count, 0);
        if (polled < 0)
        {
            result = -1;
            break;
        }
        result += polled;
        for (nfds_t i = 0; i < count; ++i)
            if (ordinary[i].fd >= 0 || fds[i].fd < 0) fds[i].revents = ordinary[i].revents;
        if (result || timeout == 0) break;
        int64_t now = timeout < 0 ? 0 : monotonic_ms();
        if (now < 0)
        {
            result = -1;
            break;
        }
        int64_t remaining = timeout < 0 ? 10 : deadline - now;
        if (remaining <= 0) break;
        int pause = remaining > 10 ? 10 : (int)remaining;
        if (libc_poll(ordinary, count, pause) < 0) result = -1;
    }
    int error = errno;
    free(ordinary);
    errno = error;
    return result;
}
