#include "../kernel/audio/audio.cpp"
#include <atomic>
#include <cstdarg>
#include <cstdlib>
#include <cstdio>
#include <thread>

UserInfo test_user{XUT_Root, {true}};
thread_local unsigned spin_depth;
static page_directory_t directory;
static Process owner{&directory}, outsider{&directory};
static thread_local Task task{&owner};
static PROCESSOR_INFO cpu;
static std::atomic<uint64_t> clock_ns{1};
static uint64_t progress_delay_ns, startup_log_delay_ns;
static char failure_log[1024];
bool bad_copy;
void (*copy_hook)();
static bool signal_pending;
static unsigned dma_starts, dma_stops, dma_aborts;
static uint64_t dma_completed;
static int dma_error, start_error;
tcb_t get_current_task() { return &task; }
PROCESSOR_INFO *get_current_cpu() { return &cpu; }
void write_serial_fmt(const char *format, ...)
{
    assert(!spin_depth);
    if (std::strstr(format, "audio: starting shared") || std::strstr(format, "audio: shared"))
        clock_ns += startup_log_delay_ns;
    if (std::strncmp(format, "audio: DMA progress stalled/lost", 31) != 0) return;
    va_list args;
    va_start(args, format);
    std::vsnprintf(failure_log, sizeof(failure_log), format, args);
    va_end(args);
}
static uint64_t failure_value(const char *name)
{
    const char *value = std::strstr(failure_log, name);
    assert(value);
    return std::strtoull(value + std::strlen(name), nullptr, 10);
}
uint64_t nanoTime() { return clock_ns.load(); }
void scheduler_sleep_ns(uint64_t n) { assert(!spin_depth); clock_ns += n; std::this_thread::yield(); }
bool signals_pending_quick(tcb_t) { return signal_pending; }
bool hda_audio_available() { return true; }
int hda_audio_start() { assert(!spin_depth); ++dma_starts; dma_completed = 0; return start_error; }
void hda_audio_stop() { assert(!spin_depth); ++dma_stops; }
int hda_audio_progress(uint64_t *n) { *n = dma_completed; clock_ns += progress_delay_ns; return dma_error; }
int hda_audio_refill(uint64_t, const int16_t *) { assert(!spin_depth); return 0; }
void hda_audio_abort() { assert(!spin_depth); ++dma_aborts; }

static XAudioHandle open(uint32_t rate = 48000, uint32_t channels = 2, uint32_t capacity = 256)
{
    XAudioDesc d{sizeof(d), 1, 0, XAUDIO_PLAYBACK, XAUDIO_S16_LE, rate, channels, capacity, 1, {0, 0}};
    XAudioHandle id = 0;
    assert(audio_syscall(XAUDIO_OP_OPEN, (uint64_t)&d, (uint64_t)&id, 0, 0) == 0);
    return id;
}

static XAudioStatus query(uint64_t id)
{
    XAudioStatus s{}; s.size = sizeof(s); s.version = 1;
    assert(audio_syscall(XAUDIO_OP_QUERY, id, (uint64_t)&s, 0, 0) == 0);
    return s;
}

static void control(uint64_t id, uint32_t command)
{
    assert(audio_syscall(XAUDIO_OP_CONTROL, id, command, 0, 0) == 0);
}

int main()
{
    backend_state = 0;
    assert(audio_pcm::saturate(65536) == 32767 && audio_pcm::saturate(-65536) == -32768);
    assert(audio_pcm::interpolate(-30000, 30000, 24000) == 0);
    int16_t pcm[512];
    for (auto &sample : pcm) sample = 20000;
    auto a = open(), b = open(44100, 1);
    assert(audio_syscall(XAUDIO_OP_WRITE, a, (uint64_t)pcm, 500, 0) == 256);
    assert(audio_syscall(XAUDIO_OP_WRITE, a, (uint64_t)pcm, 1, 0) == -EAGAIN);
    assert(audio_syscall(XAUDIO_OP_WRITE, a, (uint64_t)pcm, 1, 2) == -ETIMEDOUT);
    signal_pending = true;
    assert(audio_syscall(XAUDIO_OP_WRITE, a, (uint64_t)pcm, 1, -1) == -EINTR);
    signal_pending = false;
    assert(audio_syscall(XAUDIO_OP_WRITE, b, (uint64_t)pcm, 200, 0) == 200);
    control(a, XAUDIO_START); control(b, XAUDIO_START);
    render(0);
    assert(output[0] == 32767 && output[1] == 32767); // Two applications mix and saturate.
    auto s = query(a);
    assert(s.played_frames == 0 && s.pending_frames == 256); // Mixing isn't hardware playback.
    control(a, XAUDIO_DRAIN);
    assert(query(a).state == XAUDIO_DRAINING);
    complete(0);
    assert(query(a).played_frames == 256 && query(a).events & XAUDIO_DRAINED);
    uint32_t event = 0;
    assert(audio_syscall(XAUDIO_OP_WAIT, a, XAUDIO_DRAINED, 0, (uint64_t)&event) == 0);
    assert(event == XAUDIO_DRAINED);
    control(b, XAUDIO_PAUSE);
    assert(audio_syscall(XAUDIO_OP_WRITE, b, (uint64_t)pcm, 100, 0) == 100);
    render(1); complete(1);
    assert(query(b).pending_frames == 100);
    control(b, XAUDIO_RESUME);
    audio_syscall(XAUDIO_OP_VOLUME, b, 32768, 0, 0);
    render(0); assert(output[0] == 10000); complete(0);
    control(b, XAUDIO_STOP);
    assert(audio_syscall(XAUDIO_OP_WRITE, b, (uint64_t)pcm, 100, 0) == 100);
    audio_syscall(XAUDIO_OP_MUTE, b, 1, 0, 0);
    control(b, XAUDIO_DRAIN); render(0);
    for (auto sample : output) assert(sample == 0);
    complete(0); assert(query(b).events & XAUDIO_DRAINED);
    task.parent_group = &outsider;
    assert(audio_syscall(XAUDIO_OP_CLOSE, a, 0, 0, 0) == -EBADF);
    task.parent_group = &owner;
    assert(audio_syscall(XAUDIO_OP_CLOSE, a, 0, 0, 0) == 0);
    auto reused = open(); assert(reused != a);
    assert(audio_syscall(XAUDIO_OP_WRITE, a, (uint64_t)pcm, 1, 0) == -EBADF);
    bad_copy = true;
    assert(audio_syscall(XAUDIO_OP_WRITE, reused, (uint64_t)pcm, 1, 0) == -EFAULT);
    bad_copy = false;
    // A STOP while user memory is being copied invalidates the pending publication.
    copy_hook = [] { for (auto &slot : streams) if (slot.s.id) { ++slot.s.stops; } };
    assert(audio_syscall(XAUDIO_OP_WRITE, reused, (uint64_t)pcm, 1, 0) == -EINTR);
    audio_process_exit(&owner);
    assert(audio_syscall(XAUDIO_OP_CLOSE, reused, 0, 0, 0) == -EBADF);
    // Exhausting a queue exactly at a DMA boundary is not an underrun; only
    // a subsequent period that actually lacks running PCM must count one.
    auto exact_period = open(48000, 2, audio_pcm::period);
    for (unsigned i = 0; i < audio_pcm::period / 256; ++i)
        assert(audio_syscall(XAUDIO_OP_WRITE, exact_period, (uint64_t)pcm, 256, 0) == 256);
    control(exact_period, XAUDIO_START);
    uint64_t prior_underruns = render_underruns;
    render(0);
    assert(render_underruns == prior_underruns);
    render(1);
    assert(render_underruns == prior_underruns + 1);
    audio_process_exit(&owner);
    // Every accepted source frame, including the final short period, drains at all rates.
    for (auto rate : audio_pcm::rates)
    {
        auto id = open(rate, 1);
        assert(audio_syscall(XAUDIO_OP_WRITE, id, (uint64_t)pcm, 13, 0) == 13);
        control(id, XAUDIO_DRAIN); render(0);
        assert(query(id).state == XAUDIO_DRAINING);
        complete(0);
        assert(query(id).played_frames == 13 && query(id).pending_frames == 0);
        assert(query(id).events & XAUDIO_DRAINED);
        audio_process_exit(&owner);
    }
    // SB16's 44.1k output must retire all 48k source frames, including a
    // two-frame downsampling step and a short final DMA period.
    output_rate = 44100;
    for (auto rate : audio_pcm::rates)
    {
        auto id = open(rate, 1, 4096);
        for (unsigned i = 0; i < 12; ++i)
            assert(audio_syscall(XAUDIO_OP_WRITE, id, (uint64_t)pcm, 256, 0) == 256);
        control(id, XAUDIO_DRAIN);
        for (unsigned i = 0; i < 20 && query(id).state == XAUDIO_DRAINING; ++i)
        {
            render(i % AUDIO_OUTPUT_PERIODS);
            complete(i % AUDIO_OUTPUT_PERIODS);
        }
        assert(query(id).played_frames == 3072 && query(id).pending_frames == 0);
        assert(query(id).events & XAUDIO_DRAINED);
        audio_process_exit(&owner);
    }
    auto starved = open(48000, 1);
    control(starved, XAUDIO_START);
    for (unsigned i = 0; i < 100; ++i)
    {
        assert(audio_syscall(XAUDIO_OP_WRITE, starved, (uint64_t)pcm, 1, 0) == 1);
        render(0);
        assert(find(&owner, starved)->phase < output_rate);
        complete(0);
    }
    assert(query(starved).played_frames == 100);
    audio_process_exit(&owner);
    output_rate = 48000;
    XAudioDeviceSettings settings{sizeof(settings), 1, 32768, 0, 0, 0};
    test_user.user_type = XUT_Visitor;
    assert(audio_syscall(XAUDIO_OP_SET_SETTINGS, (uint64_t)&settings, 0, 0, 0) == -EACCES);
    test_user.user_type = XUT_Admin;
    assert(audio_syscall(XAUDIO_OP_SET_SETTINGS, (uint64_t)&settings, 0, 0, 0) == 0);
    auto master_stream = open();
    assert(audio_syscall(XAUDIO_OP_WRITE, master_stream, (uint64_t)pcm, 13, 0) == 13);
    control(master_stream, XAUDIO_DRAIN); render(0);
    assert(output[0] == 10000); complete(0);
    audio_process_exit(&owner);
    // Exec changes the image identity even if a late old-image call still has an ID.
    auto old_image = open();
    page_directory_t new_directory;
    owner.pagedir = &new_directory;
    assert(audio_syscall(XAUDIO_OP_CLOSE, old_image, 0, 0, 0) == -EBADF);
    render(0);
    owner.pagedir = &directory;
    auto failed = open(); fail_backend();
    assert(query(failed).state == XAUDIO_ERROR);
    assert(audio_syscall(XAUDIO_OP_WRITE, failed, (uint64_t)pcm, 1, 0) == -EIO);
    audio_process_exit(&owner);

    // Boot, stopped streams and a long permission dialog must never run DMA
    // or turn an otherwise healthy device into a permanent -EIO.
    Backend backend = {};
    clock_ns += 35000000000ULL;
    service_backend(backend);
    assert(!dma_starts && !backend.running);
    auto first = open();
    assert(audio_syscall(XAUDIO_OP_WRITE, first, (uint64_t)pcm, 13, 0) == 13);
    service_backend(backend);
    assert(!dma_starts); // Queued but not started by the application.
    control(first, XAUDIO_DRAIN);
    startup_log_delay_ns = 300000000; // A slow VMware UART must precede DMA.
    service_backend(backend);
    startup_log_delay_ns = 0;
    assert(backend.last_progress == nanoTime());
    assert(dma_starts == 1 && backend.running);
    // A receipt stays live for the entire eight-period hardware ring.
    for (dma_completed = 1; dma_completed <= AUDIO_OUTPUT_PERIODS; ++dma_completed)
    {
        service_backend(backend);
        assert(backend.running && query(first).played_frames == 0);
    }
    service_backend(backend);
    assert(query(first).played_frames == 13 && query(first).events & XAUDIO_DRAINED);
    service_backend(backend);
    assert(!backend.running && dma_stops == 1);
    clock_ns += 60000000000ULL;
    service_backend(backend);
    assert(!backend.running && dma_starts == 1);

    auto second = open();
    assert(audio_syscall(XAUDIO_OP_WRITE, second, (uint64_t)pcm, 13, 0) == 13);
    control(second, XAUDIO_START);
    service_backend(backend);
    assert(dma_starts == 2 && backend.running);
    // A paused LPIB need not imply the worker was starved: keep servicing at
    // 1ms while no period completes, then include deferred driver-log delay.
    for (unsigned i = 0; i < 240; ++i)
    {
        clock_ns += 1000000;
        service_backend(backend);
    }
    clock_ns += 1000000;
    progress_delay_ns = 7000000;
    dma_error = -EIO;
    service_backend(backend);
    progress_delay_ns = 0;
    assert(failure_value(" service_gap_ns=") == 1000000);
    assert(failure_value(" max_service_gap_ns=") == 1000000);
    assert(failure_value(" last_service_age_ns=") == 7000000);
    assert(failure_value(" last_progress_age_ns=") == 248000000);
    assert(failure_value(" elapsed_ns=") == 248000000);
    assert(failure_value(" worker_tid=") == 77 && failure_value(" worker_cpu=") == 2);
    assert(failure_value(" current_cpu=") == 2);
    assert(!backend.running && query(second).state == XAUDIO_ERROR && backend_state == 0);
    assert(audio_syscall(XAUDIO_OP_WRITE, second, (uint64_t)pcm, 1, 0) == -EIO);
    unsigned aborted = dma_aborts;
    service_backend(backend);
    assert(dma_starts == 2 && dma_aborts == aborted); // Never replay a failed stream.
    dma_error = 0;
    auto retry = open();
    assert(audio_syscall(XAUDIO_OP_WRITE, retry, (uint64_t)pcm, 13, 0) == 13);
    control(retry, XAUDIO_START);
    service_backend(backend);
    assert(dma_starts == 3 && backend.running && query(retry).state == XAUDIO_RUNNING);
    // A real active-playback deadline is still fatal to its handles.
    clock_ns += 239000000;
    dma_completed = AUDIO_OUTPUT_PERIODS;
    service_backend(backend);
    assert(failure_value(" service_gap_ns=") == 239000000);
    assert(failure_value(" max_service_gap_ns=") == 239000000);
    assert(failure_value(" last_service_age_ns=") == 0);
    assert(failure_value(" last_progress_age_ns=") == 239000000);
    assert(!backend.running && query(retry).state == XAUDIO_ERROR);
    // The legacy sound interface may own the controller before XAudio's
    // first start. A refused start must not stop that owner's active DMA.
    auto busy_device = open();
    assert(audio_syscall(XAUDIO_OP_WRITE, busy_device, (uint64_t)pcm, 13, 0) == 13);
    control(busy_device, XAUDIO_START);
    start_error = -EBUSY;
    aborted = dma_aborts;
    unsigned stopped = dma_stops;
    service_backend(backend);
    assert(!backend.running && query(busy_device).state == XAUDIO_ERROR && backend_state == 0);
    assert(dma_aborts == aborted && dma_stops == stopped);
    auto cannot_start = open();
    assert(audio_syscall(XAUDIO_OP_WRITE, cannot_start, (uint64_t)pcm, 13, 0) == 13);
    control(cannot_start, XAUDIO_START);
    start_error = -EIO;
    service_backend(backend);
    assert(!backend.running && query(cannot_start).state == XAUDIO_ERROR && backend_state == 0);
    assert(dma_aborts == aborted && dma_stops == stopped);
    start_error = 0;
    auto after_start_failure = open();
    assert(audio_syscall(XAUDIO_OP_WRITE, after_start_failure, (uint64_t)pcm, 13, 0) == 13);
    control(after_start_failure, XAUDIO_START);
    service_backend(backend);
    assert(backend.running && query(after_start_failure).state == XAUDIO_RUNNING);
    audio_process_exit(&owner);
    service_backend(backend);
    assert(!backend.running);
    std::puts("XAudio core: PASS");
}
