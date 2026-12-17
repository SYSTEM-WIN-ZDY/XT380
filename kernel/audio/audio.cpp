#include <audio.h>
#include <audio_backend.h>
#include <syscall/xapi_user.h>
#include <syscall/signal.h>
#include <user/user.h>
#include "pcm.h"

namespace
{
// Storage never moves or gets freed. A generation check after every user copy
// prevents writes into a slot reused by Close/exec on another CPU. Locks cover
// metadata and at most 256 PCM frames, never user copies, mixing or waits.
struct State
{
    pcb_t owner;
    page_directory_t *directory;
    uint64_t id, submitted, played, dropped, inflight, underruns, stops;
    uint32_t state, rate, channels, capacity, wakeup, head, count, phase, volume, muted;
    bool drained;
};
struct Stream
{
    State s;
    int16_t pcm[XAUDIO_MAX_BUFFER_FRAMES * 2];
};
struct Receipt
{
    uint64_t id;
    uint32_t frames;
};
struct Pair
{
    int16_t left, right, next_left, next_right;
    uint32_t phase;
};
static spin_t lock = SPIN_INIT;
static Stream streams[XAUDIO_MAX_STREAMS];
static Receipt receipts[AUDIO_OUTPUT_PERIODS][XAUDIO_MAX_STREAMS];
static uint64_t next_id;
static uint32_t master_volume = XAUDIO_VOLUME_ONE, master_muted;
static int backend_state = -EAGAIN;
static int64_t mixed[audio_pcm::period * 2];
static int16_t output[audio_pcm::period * 2];
static uint64_t render_underruns;
static uint32_t output_rate = 48000;

static State *find(pcb_t owner, uint64_t id)
{
    if (!id) return NULL;
    for (Stream &stream : streams)
        if (stream.s.id == id && stream.s.owner == owner && stream.s.directory == owner->pagedir) return &stream.s;
    return NULL;
}

static uint32_t events(const State &s)
{
    if (s.state == XAUDIO_ERROR) return XAUDIO_FAILED;
    uint32_t value = s.drained ? XAUDIO_DRAINED : 0;
    if (s.state != XAUDIO_DRAINING && s.capacity - s.count >= s.wakeup) value |= XAUDIO_WRITABLE;
    return value;
}

static void finish(State &s)
{
    if (s.state == XAUDIO_DRAINING && !s.count && !s.inflight)
    {
        s.state = XAUDIO_READY;
        s.drained = true;
        s.phase = 0;
    }
}

static void fail_streams()
{
    spin_lock(&lock);
    for (Stream &stream : streams)
        if (stream.s.id) stream.s.state = XAUDIO_ERROR;
    spin_unlock(&lock);
}

static void fail_backend()
{
    audio_backend()->abort();
    // A lost DMA deadline invalidates these handles, not the device for the
    // rest of the boot. A new stream can start a fresh, zero-filled DMA ring.
    fail_streams();
}

static void render(unsigned slot)
{
    memset(mixed, 0, sizeof(mixed));
    for (unsigned index = 0; index < XAUDIO_MAX_STREAMS; ++index)
    {
        Receipt receipt = {};
        bool underrun = false;
        for (unsigned base = 0; base < audio_pcm::period; base += 64)
        {
            Pair pairs[64];
            unsigned n = 0;
            uint32_t gain = 0;
            spin_lock(&lock);
            Stream &stream = streams[index];
            State &s = stream.s;
            if (s.id && s.directory != s.owner->pagedir) s = {};
            if (s.id && (!receipt.id || receipt.id == s.id) &&
                (s.state == XAUDIO_RUNNING || s.state == XAUDIO_DRAINING))
            {
                receipt.id = s.id;
                gain = s.muted ? 0 : s.volume;
                for (; n < 64 && s.count; ++n)
                {
                    unsigned current = s.head * 2;
                    unsigned next = s.count > 1 ? ((s.head + 1) % s.capacity) * 2 : current;
                    pairs[n] = {stream.pcm[current], stream.pcm[current + 1],
                                stream.pcm[next], stream.pcm[next + 1], s.phase};
                    s.phase += s.rate;
                    while (s.phase >= output_rate && s.count)
                    {
                        s.phase -= output_rate;
                        s.head = (s.head + 1) % s.capacity;
                        --s.count;
                        ++s.inflight;
                        ++receipt.frames;
                    }
                    // An underrun has no further source frame to skip. Keep
                    // interpolation fractional when new PCM is queued later.
                    if (!s.count && s.phase >= output_rate) s.phase %= output_rate;
                }
                if (!s.count && n < 64 && s.state == XAUDIO_RUNNING && !underrun)
                {
                    ++s.underruns;
                    underrun = true;
                }
            }
            spin_unlock(&lock);
            if (!n) break;
            // Interpolation and gain/mixing run with interrupts and scheduling available.
            for (unsigned j = 0; j < n; ++j)
            {
                const Pair &p = pairs[j];
                unsigned offset = (base + j) * 2;
                mixed[offset] += (int64_t)audio_pcm::interpolate(p.left, p.next_left, p.phase, output_rate) * gain / 65536;
                mixed[offset + 1] +=
                    (int64_t)audio_pcm::interpolate(p.right, p.next_right, p.phase, output_rate) * gain / 65536;
            }
        }
        if (underrun) ++render_underruns;
        receipts[slot][index] = receipt;
    }
    spin_lock(&lock);
    uint32_t master = master_muted ? 0 : master_volume;
    spin_unlock(&lock);
    for (unsigned i = 0; i < audio_pcm::period * 2; ++i)
        output[i] = audio_pcm::saturate(mixed[i] * master / XAUDIO_VOLUME_ONE);
}

static void complete(unsigned slot)
{
    spin_lock(&lock);
    for (unsigned i = 0; i < XAUDIO_MAX_STREAMS; ++i)
    {
        const Receipt &r = receipts[slot][i];
        State &s = streams[i].s;
        if (r.id && s.id == r.id)
        {
            s.played += r.frames;
            s.inflight -= r.frames;
            finish(s);
        }
    }
    spin_unlock(&lock);
}

struct Backend
{
    bool running;
    uint64_t completed, last_progress;
    uint64_t last_service, max_service_gap;
};

static bool playback_pending()
{
    bool pending = false;
    spin_lock(&lock);
    for (Stream &stream : streams)
    {
        State &s = stream.s;
        if (s.id && s.directory != s.owner->pagedir) s = {};
        if (s.id && s.state != XAUDIO_ERROR &&
            (s.inflight || (s.count && (s.state == XAUDIO_RUNNING || s.state == XAUDIO_DRAINING))))
            pending = true;
    }
    spin_unlock(&lock);
    return pending;
}

static void service_backend(Backend &backend)
{
    uint64_t service_gap = 0;
    if (backend.running)
    {
        uint64_t now = nanoTime();
        service_gap = now - backend.last_service;
        if (service_gap > backend.max_service_gap) backend.max_service_gap = service_gap;
        backend.last_service = now;
    }
    if (!playback_pending())
    {
        if (backend.running)
        {
            // Every live receipt has retired. Stop before an idle GUI, file
            // picker or permission dialog can turn silence into a DMA fault.
            audio_backend()->stop();
            // Log only after playback has drained, outside all IRQ/spin locks.
            // This exposes scheduler latency without adding per-period I/O.
            write_serial_fmt("audio: playback drained periods=%llu max_service_gap_ns=%llu "
                             "underrun_periods=%llu irqs=%llu\n",
                             (unsigned long long)backend.completed,
                             (unsigned long long)backend.max_service_gap,
                             (unsigned long long)render_underruns,
                             (unsigned long long)audio_backend()->interrupt_count());
            backend = {};
        }
        return;
    }
    if (!backend.running)
    {
        memset(receipts, 0, sizeof(receipts));
        render_underruns = 0;
        // Serial I/O may stall on a virtual UART. Describe the session while
        // DMA is still stopped, so logging cannot consume its first ring.
        write_serial_fmt("audio: starting shared %s (%u Hz, %u x %u frames)\n", audio_backend()->name,
                         output_rate, AUDIO_OUTPUT_PERIODS, AUDIO_OUTPUT_FRAMES);
        int result = audio_backend()->start();
        if (result)
        {
            write_serial_fmt("audio: output start failed: %d\n", result);
            // A busy device still belongs to its previous user. The driver
            // handles its own failed initialization; do not abort unowned DMA.
            fail_streams();
            return;
        }
        uint64_t started = nanoTime();
        backend = {true, 0, started, started, 0};
    }
    uint64_t now = 0;
    int progress = audio_backend()->progress(&now);
    uint64_t observed = nanoTime();
    uint64_t elapsed = observed - backend.last_progress;
    if (progress < 0 || now >= backend.completed + AUDIO_OUTPUT_PERIODS)
    {
        tcb_t task = get_current_task();
        PROCESSOR_INFO *cpu = get_current_cpu();
        // A long time since the last refill can also mean DMA paused while
        // this worker kept polling. Preserve the entry-to-entry service gap
        // separately; the progress call may itself print a deferred failure.
        write_serial_fmt("audio: DMA progress stalled/lost (completed=%llu previous=%llu result=%d elapsed_ns=%llu "
                         "service_gap_ns=%llu max_service_gap_ns=%llu last_service_age_ns=%llu "
                         "last_progress_age_ns=%llu worker_tid=%llu worker_cpu=%llu current_cpu=%llu)\n",
                         (unsigned long long)now, (unsigned long long)backend.completed, progress,
                         (unsigned long long)elapsed, (unsigned long long)service_gap,
                         (unsigned long long)backend.max_service_gap,
                         (unsigned long long)(observed - backend.last_service), (unsigned long long)elapsed,
                         task ? (unsigned long long)task->tid : (unsigned long long)-1,
                         task ? (unsigned long long)task->cpu_id : (unsigned long long)-1,
                         cpu ? (unsigned long long)cpu->processor_id : (unsigned long long)-1);
        fail_backend();
        backend = {};
        return;
    }
    while (now != backend.completed)
    {
        unsigned slot = backend.completed % AUDIO_OUTPUT_PERIODS;
        complete(slot);
        render(slot);
        if (audio_backend()->refill(backend.completed + 1, output) < 0)
        {
            write_serial_string("audio: DMA refill deadline missed\n");
            fail_backend();
            backend = {};
            return;
        }
        ++backend.completed;
        backend.last_progress = nanoTime();
    }
}

static void worker(void *)
{
    Backend backend = {};
    audio_backend()->set_worker(get_current_task());
    // Open may allocate a software stream without starting hardware. DMA is
    // needed only for queued playback or receipts still in flight.
    __atomic_store_n(&backend_state, 0, __ATOMIC_RELEASE);
    for (;;)
    {
        service_backend(backend);
        scheduler_sleep_ns(1000000);
    }
}

static int wait_step(uint64_t start, int64_t timeout)
{
    if (signals_pending_quick(get_current_task())) return -EINTR;
    if (!timeout) return -EAGAIN;
    if (timeout > 0 && nanoTime() - start >= (uint64_t)timeout * 1000000ULL) return -ETIMEDOUT;
    scheduler_sleep_ns(1000000);
    return 0;
}

static int open_stream(pcb_t owner, const XAudioDesc &d, uint64_t *id)
{
    if (d.size != sizeof(d) || d.version != XAUDIO_ABI_VERSION || d.reserved[0] || d.reserved[1]) return -EINVAL;
    if (d.device > 1) return -ENODEV;
    if (d.direction != XAUDIO_PLAYBACK) return -EOPNOTSUPP;
    if (d.format != XAUDIO_S16_LE || !audio_pcm::supported(d.sample_rate) || !d.channels || d.channels > 2)
        return -EOPNOTSUPP;
    uint32_t capacity = d.buffer_frames ? d.buffer_frames : 4096;
    uint32_t wakeup = d.wakeup_frames ? d.wakeup_frames : 1;
    if (capacity < 256 || capacity > XAUDIO_MAX_BUFFER_FRAMES || wakeup > capacity) return -EINVAL;
    uint64_t start = nanoTime();
    int result;
    while ((result = __atomic_load_n(&backend_state, __ATOMIC_ACQUIRE)) == -EAGAIN)
    {
        if (!audio_backend()) return -ENODEV;
        int error = wait_step(start, 5000);
        if (error) return error;
    }
    if (result) return result;
    spin_lock(&lock);
    for (Stream &stream : streams)
    {
        if (stream.s.id) continue;
        State s = {};
        s.id = ++next_id;
        if (!s.id) s.id = ++next_id;
        s.owner = owner;
        s.directory = owner->pagedir;
        s.state = XAUDIO_READY;
        s.rate = d.sample_rate;
        s.channels = d.channels;
        s.capacity = capacity;
        s.wakeup = wakeup;
        s.volume = XAUDIO_VOLUME_ONE;
        stream.s = s;
        *id = s.id;
        spin_unlock(&lock);
        return 0;
    }
    spin_unlock(&lock);
    return -ENOSPC;
}
}

void audio_init()
{
    if (audio_backend()) output_rate = audio_backend()->rate;
    if (!audio_backend())
    {
        __atomic_store_n(&backend_state, -ENODEV, __ATOMIC_RELEASE);
        return;
    }
    int64_t result = (int64_t)create_kernel_thread((void *)worker, NULL, (char *)"audio", NULL);
    if (result < 0) __atomic_store_n(&backend_state, (int)result, __ATOMIC_RELEASE);
}

void audio_process_exit(pcb_t owner)
{
    spin_lock(&lock);
    for (Stream &stream : streams)
        if (stream.s.owner == owner) stream.s = {};
    spin_unlock(&lock);
}

extern "C" void OpenXJ380Audio_ReleaseProcess(void *owner)
{
    audio_process_exit((pcb_t)owner);
}

XAudioResult audio_syscall(uint64_t operation, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    tcb_t task = get_current_task();
    pcb_t owner = task ? task->parent_group : NULL;
    page_directory_t *directory = xapi_current_pagedir();
    if (!owner || !directory) return -EFAULT;
    if (operation == XAUDIO_OP_ENUM)
    {
        if (!audio_backend()) return 0;
        uint64_t id = 1;
        if (!a && !b) return 1;
        if (!b) return -ENOSPC;
        return copy_to_user_pagedir(directory, (void *)a, &id, sizeof(id)) ? 1 : -EFAULT;
    }
    if (operation == XAUDIO_OP_DEVICE)
    {
        if (a > 1 || !audio_backend()) return -ENODEV;
        XAudioDeviceInfo info = {};
        uint32_t header[2];
        if (!copy_from_user_pagedir(directory, header, (void *)b, sizeof(header))) return -EFAULT;
        if (header[0] != sizeof(info) || header[1] != XAUDIO_ABI_VERSION) return -EINVAL;
        info.size = sizeof(info);
        info.version = XAUDIO_ABI_VERSION;
        info.device = 1;
        info.directions = XAUDIO_PLAYBACK;
        info.format = XAUDIO_S16_LE;
        info.native_rate = output_rate;
        info.native_channels = 2;
        info.period_frames = 1024;
        info.hardware_buffer_frames = 1024 * AUDIO_OUTPUT_PERIODS;
        info.max_streams = XAUDIO_MAX_STREAMS;
        info.max_buffer_frames = XAUDIO_MAX_BUFFER_FRAMES;
        info.rate_count = 8;
        memcpy(info.rates, audio_pcm::rates, sizeof(info.rates));
        strncpy(info.name, audio_backend()->name, sizeof(info.name) - 1);
        return copy_to_user_pagedir(directory, (void *)b, &info, sizeof(info)) ? 0 : -EFAULT;
    }
    if (operation == XAUDIO_OP_GET_SETTINGS || operation == XAUDIO_OP_SET_SETTINGS)
    {
        XAudioDeviceSettings settings = {};
        bool write = operation == XAUDIO_OP_SET_SETTINGS;
        uint64_t address = write ? a : b;
        if (!copy_from_user_pagedir(directory, &settings, (void *)address, sizeof(settings))) return -EFAULT;
        if (settings.size != sizeof(settings) || settings.version != XAUDIO_ABI_VERSION) return -EINVAL;
        if ((write ? settings.device : a) > 1 || !audio_backend()) return -ENODEV;
        if (write)
        {
            UserInfo *user = task_effective_user();
            if (!user || (user->user_type != XUT_Root && user->user_type != XUT_System &&
                user->user_type != XUT_Admin && !(user->user_type == XUT_Custom && user->user_prms.ChangeSettings)))
                return -EACCES;
            if (settings.volume_q16 > XAUDIO_VOLUME_ONE || settings.muted > 1 || settings.reserved) return -EINVAL;
        }
        spin_lock(&lock);
        if (write)
        {
            master_volume = settings.volume_q16;
            master_muted = settings.muted;
        }
        settings = {sizeof(settings), XAUDIO_ABI_VERSION, master_volume, master_muted, 1, 0};
        spin_unlock(&lock);
        if (write) return 0;
        return copy_to_user_pagedir(directory, (void *)address, &settings, sizeof(settings)) ? 0 : -EFAULT;
    }
    if (operation == XAUDIO_OP_OPEN)
    {
        XAudioDesc desc;
        if (!copy_from_user_pagedir(directory, &desc, (void *)a, sizeof(desc))) return -EFAULT;
        uint64_t id = 0;
        int result = open_stream(owner, desc, &id);
        if (result) return result;
        if (copy_to_user_pagedir(directory, (void *)b, &id, sizeof(id))) return 0;
        spin_lock(&lock);
        State *s = find(owner, id);
        if (s) *s = {};
        spin_unlock(&lock);
        return -EFAULT;
    }
    if (operation == XAUDIO_OP_WRITE || operation == XAUDIO_OP_WAIT)
    {
        int64_t timeout = (int64_t)(operation == XAUDIO_OP_WRITE ? d : c);
        if (timeout < -1 || timeout > 2147483647LL) return -EINVAL;
        if (operation == XAUDIO_OP_WRITE && c > 0xffffffffULL) return -EINVAL;
        if (operation == XAUDIO_OP_WAIT && (!b || (b & ~31ULL))) return -EINVAL;
        uint64_t start = nanoTime(), stops = 0;
        bool first = true;
        for (;;)
        {
            spin_lock(&lock);
            State *s = find(owner, a);
            if (!s)
            {
                spin_unlock(&lock);
                return first ? -EBADF : -EINTR;
            }
            if (!first && stops != s->stops)
            {
                spin_unlock(&lock);
                return -EINTR;
            }
            first = false;
            stops = s->stops;
            uint32_t ready = events(*s) & ((uint32_t)b | XAUDIO_FAILED | XAUDIO_DEVICE_LOST);
            if (operation == XAUDIO_OP_WAIT && ready)
            {
                spin_unlock(&lock);
                return copy_to_user_pagedir(directory, (void *)d, &ready, sizeof(ready)) ? 0 : -EFAULT;
            }
            if (operation == XAUDIO_OP_WRITE)
            {
                if (!c || s->state == XAUDIO_ERROR || s->state == XAUDIO_DRAINING)
                {
                    int result = !c ? 0 : s->state == XAUDIO_ERROR ? -EIO : -EBUSY;
                    spin_unlock(&lock);
                    return result;
                }
                uint32_t n = (uint32_t)c;
                if (n > 256) n = 256;
                if (n > s->capacity - s->count) n = s->capacity - s->count;
                uint32_t channels = s->channels;
                spin_unlock(&lock);
                if (n)
                {
                    int16_t pcm[512];
                    if (!copy_from_user_pagedir(directory, pcm, (void *)b, n * channels * 2)) return -EFAULT;
                    spin_lock(&lock);
                    s = find(owner, a);
                    if (!s || s->stops != stops || s->state == XAUDIO_DRAINING || s->state == XAUDIO_ERROR)
                    {
                        spin_unlock(&lock);
                        return -EINTR;
                    }
                    if (n > s->capacity - s->count) n = s->capacity - s->count;
                    if (n)
                    {
                        Stream *stream = (Stream *)s; // State is the first member.
                        for (unsigned j = 0; j < n; ++j)
                        {
                            unsigned at = ((s->head + s->count + j) % s->capacity) * 2;
                            stream->pcm[at] = pcm[j * channels];
                            stream->pcm[at + 1] = pcm[j * channels + channels - 1];
                        }
                        s->count += n;
                        s->submitted += n;
                        s->drained = false;
                    }
                    spin_unlock(&lock);
                    if (n) return n;
                }
            }
            else spin_unlock(&lock);
            int error = wait_step(start, timeout);
            if (error) return error;
        }
    }
    if (operation == XAUDIO_OP_QUERY)
    {
        XAudioStatus status = {};
        uint32_t header[2];
        if (!copy_from_user_pagedir(directory, header, (void *)b, sizeof(header))) return -EFAULT;
        if (header[0] != sizeof(status) || header[1] != XAUDIO_ABI_VERSION) return -EINVAL;
        spin_lock(&lock);
        State *s = find(owner, a);
        if (!s)
        {
            spin_unlock(&lock);
            return -EBADF;
        }
        status.size = sizeof(status);
        status.version = XAUDIO_ABI_VERSION;
        status.device = 1;
        status.state = s->state;
        status.events = events(*s);
        status.format = XAUDIO_S16_LE;
        status.sample_rate = s->rate;
        status.channels = s->channels;
        status.buffer_frames = s->capacity;
        status.writable_frames = s->state == XAUDIO_DRAINING || s->state == XAUDIO_ERROR ? 0 : s->capacity - s->count;
        status.volume_q16 = s->volume;
        status.muted = s->muted;
        status.submitted_frames = s->submitted;
        status.played_frames = s->played;
        status.dropped_frames = s->dropped;
        status.pending_frames = s->count + s->inflight;
        status.underrun_count = s->underruns;
        uint64_t hardware_ns =
            ((uint64_t)AUDIO_OUTPUT_PERIODS * AUDIO_OUTPUT_FRAMES * 1000000000ULL + output_rate - 1) / output_rate;
        status.latency_ns = (uint64_t)s->count * 1000000000ULL / s->rate + hardware_ns;
        status.timestamp_ns = nanoTime();
        status.accuracy_ns = hardware_ns;
        status.position_flags = XAUDIO_POSITION_PERIOD;
        spin_unlock(&lock);
        return copy_to_user_pagedir(directory, (void *)b, &status, sizeof(status)) ? 0 : -EFAULT;
    }
    spin_lock(&lock);
    State *s = find(owner, a);
    int result = s ? 0 : -EBADF;
    if (s)
    {
        if (operation == XAUDIO_OP_CLOSE) *s = {};
        else if (operation == XAUDIO_OP_READ) result = -EOPNOTSUPP;
        else if (operation == XAUDIO_OP_VOLUME)
        {
            if (b > XAUDIO_VOLUME_ONE) result = -EINVAL;
            else s->volume = b;
        }
        else if (operation == XAUDIO_OP_MUTE)
        {
            if (b > 1) result = -EINVAL;
            else s->muted = b;
        }
        else if (operation == XAUDIO_OP_CONTROL)
        {
            if (s->state == XAUDIO_ERROR) result = -EIO;
            else if (b == XAUDIO_STOP)
            {
                s->dropped += s->count;
                s->count = s->phase = 0;
                s->state = XAUDIO_READY;
                s->drained = false;
                ++s->stops;
            }
            else if (b == XAUDIO_DRAIN)
            {
                s->state = XAUDIO_DRAINING;
                s->drained = false;
                finish(*s);
            }
            else if (b == XAUDIO_START || b == XAUDIO_RESUME)
            {
                if (s->state == XAUDIO_DRAINING || (b == XAUDIO_START && s->state == XAUDIO_PAUSED)) result = -EBUSY;
                else
                {
                    s->state = XAUDIO_RUNNING;
                    s->drained = false;
                }
            }
            else if (b == XAUDIO_PAUSE)
            {
                if (s->state != XAUDIO_RUNNING && s->state != XAUDIO_PAUSED) result = -EBUSY;
                else s->state = XAUDIO_PAUSED;
            }
            else result = -EINVAL;
        }
        else result = -EINVAL;
    }
    spin_unlock(&lock);
    return result;
}
