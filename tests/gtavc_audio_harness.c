// SPDX-License-Identifier: Apache-2.0
// Use real open/write/poll/ioctl/close and mock only the final XAudio syscall.
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <unistd.h>

static long mock_audio(long number, unsigned long op, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d);
#define syscall mock_audio
#include "integration/mesa-minecraft-virgl/audio/oss_xaudio.c"
#undef syscall

static XAudioHandle live;
static unsigned opens, closes, writes, accepted;
static int failed, write_error, wait_error, fail_open, lose_device, fail_every_write;

static long mock_audio(long number, unsigned long op, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
{
    assert(number == XAPI_AUDIO);
    if (op == XAUDIO_OP_DEVICE)
    {
        XAudioDeviceInfo *info = (XAudioDeviceInfo *)b;
        info->directions = XAUDIO_PLAYBACK;
        info->format = XAUDIO_S16_LE;
        info->native_rate = 48000;
        info->max_buffer_frames = 8192;
        return 0;
    }
    if (op == XAUDIO_OP_OPEN)
    {
        assert(!live);
        if (fail_open) return failure(ENOSPC);
        XAudioDesc *desc = (XAudioDesc *)a;
        assert(desc->channels == 2 && desc->sample_rate == 48000);
        *(XAudioHandle *)b = live = ++opens;
        failed = 0;
        return 0;
    }

    assert(live && a == live);
    switch (op)
    {
    case XAUDIO_OP_CONTROL:
        assert(b == XAUDIO_START);
        return 0;
    case XAUDIO_OP_CLOSE:
        ++closes;
        live = 0;
        return 0;
    case XAUDIO_OP_QUERY: {
        XAudioStatus *status = (XAudioStatus *)b;
        status->state = failed ? XAUDIO_ERROR : XAUDIO_RUNNING;
        status->events = failed ? XAUDIO_FAILED : XAUDIO_WRITABLE;
        status->buffer_frames = 4096;
        status->writable_frames = failed ? 0 : 4096;
        return 0;
    }
    case XAUDIO_OP_WAIT:
        if (!failed && !(b & XAUDIO_WRITABLE))
        {
            // Recheck after recovery must be non-blocking, even for poll(events=0).
            assert(c == 0 && wait_error);
            return failure(wait_error);
        }
        *(XAudioU32 *)d = lose_device ? XAUDIO_DEVICE_LOST : failed ? XAUDIO_FAILED : XAUDIO_WRITABLE;
        return 0;
    case XAUDIO_OP_WRITE:
        ++writes;
        assert(!d); // Preserve the original O_NONBLOCK mode.
        if (write_error)
        {
            int error = write_error;
            write_error = 0;
            return failure(error);
        }
        if (fail_every_write) failed = 1;
        if (failed) return failure(EIO);
        if (c > 256) c = 256;
        accepted += c;
        return (long)c;
    default:
        assert(0);
        return -1;
    }
}

int main(void)
{
    int pcm[512] = {0};
    int fd = open("/dev/dsp", O_WRONLY | O_NONBLOCK);
    assert(fd >= 0);
    assert(write(fd, pcm, sizeof(pcm)) == 1024 && opens == 1 && writes == 1 && accepted == 256);
    write_error = EINTR;
    assert(write(fd, pcm, sizeof(pcm)) == -1 && errno == EINTR && opens == 1);
    write_error = EAGAIN;
    assert(write(fd, pcm, sizeof(pcm)) == -1 && errno == EAGAIN && opens == 1);

    // DMA can fail while a user buffer is being copied (EINTR) or before it (EIO).
    failed = 1;
    write_error = EINTR;
    assert(write(fd, pcm, sizeof(pcm)) == 1024 && opens == 2 && writes == 5 && accepted == 512);
    failed = 1;
    assert(write(fd, pcm, sizeof(pcm)) == 1024 && opens == 3 && writes == 7 && accepted == 768);
    struct pollfd p = {.fd = fd, .events = POLLOUT};
    failed = 1;
    assert(poll(&p, 1, 0) == 1 && p.revents == POLLOUT && opens == 4);
    failed = 1;
    struct PlaybackSpace space;
    assert(ioctl(fd, PCM_OUTPUTSPACE, &space) == 0 && space.available_bytes == 16384 && opens == 5);

    p.events = 0;
    failed = 1;
    wait_error = EAGAIN;
    assert(poll(&p, 1, 10) == 0 && p.revents == 0 && opens == 6);
    failed = 1;
    wait_error = ETIMEDOUT;
    assert(poll(&p, 1, 10) == 0 && p.revents == 0 && opens == 7);
    p.events = POLLOUT;
    lose_device = 1;
    assert(poll(&p, 1, 0) == 1 && p.revents == POLLERR && opens == 7);
    lose_device = 0;

    // A broken replacement is surfaced after a single retry, never replayed indefinitely.
    fail_every_write = 1;
    assert(write(fd, pcm, sizeof(pcm)) == -1 && errno == EIO && opens == 8 && writes == 9 && accepted == 768);
    fail_open = 1;
    assert(write(fd, pcm, sizeof(pcm)) == -1 && errno == ENOSPC && opens == 8 && closes == 8);
    assert(close(fd) == 0 && closes == opens);
    return 0;
}
