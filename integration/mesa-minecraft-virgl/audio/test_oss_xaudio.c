// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/soundcard.h>
#include <unistd.h>
#include <xaudio.h>

static int device_present = 1;
static int write_failure, wait_failure;
static unsigned opens, closes, starts;
static size_t transferred_frames;
static XAudioU32 readiness;
static XAudioDesc opened;
static uintptr_t active;

static long fail(int error)
{
    errno = error;
    return -1;
}

long xj380_test_audio_call(long number, ...)
{
    assert(number == XAPI_AUDIO);
    va_list args;
    va_start(args, number);
    unsigned long op = va_arg(args, unsigned long);
    uintptr_t a = va_arg(args, uintptr_t), b = va_arg(args, uintptr_t);
    uintptr_t c = va_arg(args, uintptr_t), d = va_arg(args, uintptr_t);
    va_end(args);
    if (op == XAUDIO_OP_DEVICE)
    {
        if (!device_present) return fail(ENODEV);
        XAudioDeviceInfo *info = (XAudioDeviceInfo *)b;
        assert(a == 0 && info->size == sizeof(*info) && info->version == XAUDIO_ABI_VERSION);
        info->directions = XAUDIO_PLAYBACK;
        info->format = XAUDIO_S16_LE;
        info->native_rate = 48000;
        info->max_buffer_frames = XAUDIO_MAX_BUFFER_FRAMES;
        info->rate_count = 2;
        info->rates[0] = 44100;
        info->rates[1] = 48000;
        return 0;
    }
    if (op == XAUDIO_OP_OPEN)
    {
        assert(!active);
        opened = *(XAudioDesc *)a;
        assert(opened.size == sizeof(opened) && opened.version == XAUDIO_ABI_VERSION);
        active = ++opens;
        *(XAudioHandle *)b = active;
        return 0;
    }
    assert(active && a == active);
    switch (op)
    {
    case XAUDIO_OP_CONTROL:
        assert(b == XAUDIO_START);
        ++starts;
        return 0;
    case XAUDIO_OP_WRITE:
        assert(b && c > 0 && d == 0);
        if (write_failure) return fail(write_failure);
        if (c > 256) c = 256;
        transferred_frames += c;
        return (long)c;
    case XAUDIO_OP_QUERY: {
        XAudioStatus *status = (XAudioStatus *)b;
        assert(status->size == sizeof(*status) && status->version == XAUDIO_ABI_VERSION);
        status->buffer_frames = opened.buffer_frames;
        status->writable_frames = 768;
        return 0;
    }
    case XAUDIO_OP_WAIT:
        if (wait_failure) return fail(wait_failure);
        if (!(readiness & b)) return fail(c == 0 ? EAGAIN : ETIMEDOUT);
        *(XAudioU32 *)d = readiness & b;
        return 0;
    case XAUDIO_OP_CLOSE:
        ++closes;
        active = 0;
        return 0;
    default:
        assert(0);
        return fail(ENOSYS);
    }
}

int main(void)
{
    device_present = 0;
    assert(open("/dev/dsp", O_WRONLY) == -1 && errno == ENODEV);
    device_present = 1;
    assert(open("/dev/dsp", O_RDONLY) == -1 && errno == EOPNOTSUPP);
    int fd = open("/dev/dsp", O_WRONLY | O_CLOEXEC);
    assert(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);

    int value = AFMT_QUERY;
    assert(ioctl(fd, SNDCTL_DSP_SETFMT, &value) == 0 && value == AFMT_S16_LE);
    value = 3;
    assert(ioctl(fd, SNDCTL_DSP_CHANNELS, &value) == -1 && errno == EINVAL);
    value = 2;
    assert(ioctl(fd, SNDCTL_DSP_CHANNELS, &value) == 0);
    value = 47900;
    assert(ioctl(fd, SNDCTL_DSP_SPEED, &value) == 0 && value == 48000);
    value = (8 << 16) | 11;
    assert(ioctl(fd, SNDCTL_DSP_SETFRAGMENT, &value) == 0 && value == ((8 << 16) | 11));
    assert(ioctl(fd, SNDCTL_DSP_NONBLOCK) == 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK));

    struct pollfd sound = {fd, POLLOUT, 0};
    assert(poll(&sound, 1, 0) == 1 && sound.revents == POLLOUT && !opens);
    audio_buf_info space;
    assert(ioctl(fd, SNDCTL_DSP_GETOSPACE, &space) == 0 && space.fragments == 8 && space.bytes == 16384);
    int16_t data[1024] = {0};
    assert(write(fd, data, 3) == -1 && errno == EINVAL && !opens);
    assert(write(fd, data, 0) == 0 && !opens);
    assert(write(fd, data, sizeof(data)) == 1024);
    assert(opens == 1 && starts == 1 && opened.direction == XAUDIO_PLAYBACK && opened.format == XAUDIO_S16_LE);
    assert(opened.sample_rate == 48000 && opened.channels == 2 &&
           opened.buffer_frames == 4096 && opened.wakeup_frames == 512);
    assert(write(fd, data + 512, sizeof(data) - 1024) == 1024 && transferred_frames == 512);
    assert(ioctl(fd, SNDCTL_DSP_GETOSPACE, &space) == 0 && space.fragments == 1 &&
           space.fragstotal == 8 && space.fragsize == 2048 && space.bytes == 3072);
    assert(poll(&sound, 1, 5) == 0 && sound.revents == 0);
    wait_failure = EINTR;
    assert(poll(&sound, 1, -1) == -1 && errno == EINTR);
    wait_failure = 0;
    write_failure = EAGAIN;
    assert(write(fd, data, sizeof(data)) == -1 && errno == EAGAIN && transferred_frames == 512);
    write_failure = 0;

    int pair[2];
    assert(pipe(pair) == 0);
    struct pollfd mixed[] = {sound, {pair[0], POLLIN, 0}};
    assert(write(pair[1], "x", 1) == 1);
    assert(poll(mixed, 2, 50) == 1 && !mixed[0].revents && mixed[1].revents == POLLIN);
    readiness = XAUDIO_WRITABLE;
    assert(poll(mixed, 2, 0) == 2 && mixed[0].revents == POLLOUT && mixed[1].revents == POLLIN);
    readiness = XAUDIO_DEVICE_LOST;
    assert(poll(&sound, 1, 0) == 1 && sound.revents == POLLERR);
    assert(ioctl(pair[1], FIONBIO, &(int){1}) == 0 && (fcntl(pair[1], F_GETFL) & O_NONBLOCK));
    assert(close(pair[0]) == 0 && close(pair[1]) == 0 && !closes);
    assert(ioctl(fd, SNDCTL_DSP_RESET) == 0 && closes == 1);
    assert(write(fd, data, sizeof(data)) == 1024 && opens == 2 && starts == 2);
    assert(close(fd) == 0 && closes == 2 && !active);
    return 0;
}
