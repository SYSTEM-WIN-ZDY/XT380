#include <atomic>
#include <cassert>
#include <cpu/lock.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <device.h>
#include <graphics/perf.h>
#include <graphics/window/paint_batch.h>
#include <task/pcb.h>
#include <thread>
#include <vector>

namespace {
std::atomic<uint64_t> now{1}, reads{};
device_t              registered{};
uint64_t              capabilities = 7;
TestProcess           process{73};
TestTask              task{&process};
char                  paint_log[512]{};
} // namespace

TestTask *get_current_task() { return &task; }

void graphics_diagnostics_printf(const char *format, ...)
{
    assert(!perf_spin_depth);
    va_list args;
    va_start(args, format);
    auto size = vsnprintf(paint_log, sizeof(paint_log), format, args);
    va_end(args);
    assert(size > 0 && size_t(size) < sizeof(paint_log));
}

extern "C" uint64_t gpu_now_ns()
{
    assert(!perf_spin_depth);
    ++reads;
    return now.load();
}

extern "C" G2DStatus gpu_pci_device(uint32_t index, GpuPciDevice *pci)
{
    assert(!perf_spin_depth && index == 0);
    *pci        = {};
    pci->vendor = 0x8086;
    pci->device = 0x1916;
    return G2D_OK;
}

extern "C" uint64_t g2d_driver_capabilities()
{
    assert(!perf_spin_depth);
    return capabilities;
}

int regist_device(const char *path, device_t device)
{
    assert(!path && !perf_spin_depth);
    registered = device;
    return 0;
}

int main()
{
    graphics_perf_initialize(1920, 1080);
    assert(!strcmp(registered.drive_name, "gfxperf") && registered.type == DEVICE_STREAM);
    GraphicsPerfSnapshot data{};
    assert(registered.read(0, reinterpret_cast<uint8_t *>(&data), sizeof(data) - 1, 0) == size_t(-1));
    const uint64_t before = reads;
    assert(!graphics_perf_begin(GFXPERF_APP_CALL).session);
    {
        GraphicsPerfScope disabled(GFXPERF_INTEL_UPLOAD);
        disabled.finish();
        disabled.cancel();
    }
    graphics_perf_service();
    graphics_perf_composed_present({});
    assert(reads == before); // Disabled hot paths must not read HPET.

    char start[] = "start\n", stop[] = "stop\n", bad[] = "START\n";
    assert(registered.write(0, reinterpret_cast<uint8_t *>(bad), 6, 0) == size_t(-EINVAL));
    assert(registered.write(0, reinterpret_cast<uint8_t *>(start), 6, 0) == 6);
    const uint64_t paint_reads = reads;
    const auto paint_session = graphics_perf_paint_session(process.pid);
    assert(paint_session && !graphics_perf_paint_session(0) && !graphics_perf_paint_session(process.pid + 1));
    const PaintBatchCompletion paint{2, 1, 3, 7, true, true}, unverified{};
    graphics_perf_paint_published(paint_session, &paint);
    graphics_perf_paint_published(paint_session, nullptr);
    graphics_perf_paint_published(paint_session, &unverified);
    assert(reads == paint_reads);
    assert(!graphics_perf_start(capabilities));
    assert(!graphics_perf_begin(GraphicsPerfStage(-1)).session);
    assert(!graphics_perf_begin(GFXPERF_STAGE_COUNT).session);
    auto upload  = graphics_perf_begin(GFXPERF_INTEL_UPLOAD);
    now         += 350000000;
    graphics_perf_end(GFXPERF_INTEL_UPLOAD, upload, 1920ULL * 1080 * 4);
    {
        GraphicsPerfScope rejected(GFXPERF_APP_CALL);
        now += 10000;
    }
    {
        GraphicsPerfScope accepted(GFXPERF_APP_CALL);
        now += 5000;
        accepted.finish(true, 4096);
    }
    {
        GraphicsPerfScope foreign_syscall(GFXPERF_APP_CALL);
        const uint64_t cancel_reads = reads;
        foreign_syscall.cancel();
        foreign_syscall.cancel();
        foreign_syscall.finish(false);
        assert(reads == cancel_reads); // Cancellation and an empty scope read no clock.
    }
    const auto discarded = graphics_perf_begin(GFXPERF_APP_CALL);
    graphics_perf_cancel(GFXPERF_APP_CALL, discarded);
    const auto fence       = graphics_perf_begin(GFXPERF_RENDER_FENCE);
    const auto present     = graphics_perf_begin(GFXPERF_PRESENT_FENCE);
    const auto unfinished  = graphics_perf_begin(GFXPERF_COMPOSE);
    now                   += 16666666;
    graphics_perf_commands(fence, 37, 2);
    graphics_perf_end(GFXPERF_RENDER_FENCE, fence);
    graphics_perf_composed_present(present);
    graphics_perf_end(GFXPERF_PRESENT_FENCE, present);
    assert(registered.write(0, reinterpret_cast<uint8_t *>(stop), 5, 0) == 5);
    assert(strstr(paint_log,
                  "pid=73 native_batches=1 seeded=1 partial=1 cpu_published=1 fills=2 blits=1 composites=3 device=7 "
                  "composed_presents=1"));
    assert(registered.read(0, reinterpret_cast<uint8_t *>(&data), sizeof(data), 900) == sizeof(data));
    assert(!data.active && data.width == 1920 && data.height == 1080);
    assert(data.vendor == 0x8086 && data.device == 0x1916 && data.capabilities == 7);
    assert(data.device_commands == 37 && data.cpu_commands == 2);
    const auto &sample = data.stages[GFXPERF_INTEL_UPLOAD];
    assert(sample.count == 1 && sample.started == 1 && sample.total_ns == 350000000);
    assert(sample.bytes == 8294400 && graphics_perf_p95_ns(&sample) == UINT64_MAX);
    assert(data.stages[GFXPERF_COMPOSE].started == 1 && !data.stages[GFXPERF_COMPOSE].count);
    assert(data.stages[GFXPERF_APP_CALL].failures == 1 && data.stages[GFXPERF_APP_CALL].bytes == 4096);
    assert(data.stages[GFXPERF_APP_CALL].started == 2 && data.stages[GFXPERF_APP_CALL].count == 2);
    const uint64_t stopped_reads = reads;
    graphics_perf_end(GFXPERF_COMPOSE, {}, 0, false);
    assert(reads == stopped_reads);

    // A callback accepted before stop/restart cannot contaminate the new run.
    assert(graphics_perf_start(capabilities, process.pid));
    assert(graphics_perf_paint_session(process.pid) != paint_session);
    graphics_perf_paint_published(paint_session, &paint);
    graphics_perf_cancel(GFXPERF_APP_CALL, discarded); // A previous session cannot subtract this one.
    graphics_perf_cancel(GraphicsPerfStage(-1), unfinished);
    graphics_perf_end(GFXPERF_COMPOSE, unfinished, 100);
    graphics_perf_commands(fence, 500, 500);
    graphics_perf_composed_present(present);
    const uint64_t bounds[] = {0, 250000, 250001, 500000, 500001, 1000000, 256000000, 256000001};
    for (uint64_t elapsed : bounds)
    {
        auto stamp  = graphics_perf_begin(GFXPERF_MIRROR);
        now        += elapsed;
        graphics_perf_end(GFXPERF_MIRROR, stamp, 4);
    }
    graphics_perf_snapshot(&data);
    assert(!data.device_commands && !data.stages[GFXPERF_COMPOSE].started);
    const auto &histogram = data.stages[GFXPERF_MIRROR];
    assert(histogram.count == 8 && histogram.histogram[0] == 2 && histogram.histogram[1] == 2);
    assert(histogram.histogram[2] == 2 && histogram.histogram[10] == 1 && histogram.histogram[11] == 1);
    GraphicsPerfPaintSnapshot next_paint{};
    assert(graphics_perf_stop(capabilities, &next_paint));
    assert(next_paint.owner_pid == process.pid && !next_paint.native_batches && !next_paint.device_commands &&
           !next_paint.composed_presents);

    // Concurrent writers/readers retain paired histogram/counter snapshots.
    assert(graphics_perf_start(capabilities));
    std::vector<std::thread> threads;
    for (unsigned thread = 0; thread < 4; ++thread)
        threads.emplace_back([] {
            for (unsigned i = 0; i < 2000; ++i)
            {
                const auto ignored = graphics_perf_begin(GFXPERF_SOURCE);
                graphics_perf_cancel(GFXPERF_SOURCE, ignored);
                const auto stamp = graphics_perf_begin(GFXPERF_SOURCE);
                graphics_perf_end(GFXPERF_SOURCE, stamp, 64, i % 3 != 0);
            }
        });
    for (unsigned i = 0; i < 1000; ++i)
    {
        graphics_perf_snapshot(&data);
        const auto &entry = data.stages[GFXPERF_SOURCE];
        uint64_t    total = 0;
        for (uint64_t count : entry.histogram)
            total += count;
        assert(total == entry.count && entry.started >= entry.count && entry.bytes == entry.count * 64);
    }
    for (auto &thread : threads)
        thread.join();
    graphics_perf_snapshot(&data);
    assert(data.stages[GFXPERF_SOURCE].count == 8000 && data.stages[GFXPERF_SOURCE].failures == 2668);
    assert(data.stages[GFXPERF_SOURCE].started == data.stages[GFXPERF_SOURCE].count);
    assert(graphics_perf_p95_ns(&data.stages[GFXPERF_SOURCE]) == 250000);
    assert(graphics_perf_stop(capabilities) && !graphics_perf_stop(capabilities));

    // Abandoned diagnostics are bounded by the permanent worker's watchdog.
    assert(graphics_perf_start(capabilities));
    graphics_perf_snapshot(&data);
    now = data.started_ns + 120000000000ULL;
    graphics_perf_service();
    graphics_perf_snapshot(&data);
    assert(!data.active);

    // The first enumerated controller is still Intel on this hybrid system.
    // Exercise the same devfs reads and writes used by the product GFXPERF.
    const auto start_capture = [&] { return registered.write(0, reinterpret_cast<uint8_t *>(start), 6, 0); };
    const auto stop_capture = [&] { return registered.write(0, reinterpret_cast<uint8_t *>(stop), 5, 0); };
    const auto snapshot = [&] {
        assert(registered.read(0, reinterpret_cast<uint8_t *>(&data), sizeof(data), 0) == sizeof(data));
    };
    capabilities = 0;
    assert(start_capture() == 6);
    snapshot();
    const uint64_t cpu_session = data.session;
    assert(data.active && data.vendor == 0x8086 && data.device == 0x1916 && !data.capabilities);
    capabilities = 15;
    graphics_perf_set_renderer(0x10de, 0x2d59);
    assert(start_capture() == size_t(-EBUSY));
    snapshot();
    assert(data.active && data.session == cpu_session && data.vendor == 0x8086 && !data.capabilities);
    assert(stop_capture() == size_t(-EINVAL));
    snapshot();
    assert(!data.active && data.session == cpu_session && data.vendor == 0x8086 && !data.capabilities);

    assert(start_capture() == 6);
    const auto gpu_frame = graphics_perf_begin(GFXPERF_RENDER_FENCE);
    graphics_perf_commands(gpu_frame, 3, 0);
    graphics_perf_end(GFXPERF_RENDER_FENCE, gpu_frame);
    assert(stop_capture() == 5);
    snapshot();
    assert(!data.active && data.vendor == 0x10de && data.device == 0x2d59 && data.capabilities == 15);
    assert(data.width == 1920 && data.height == 1080 && data.device_commands == 3 && !data.cpu_commands);

    assert(start_capture() == 6);
    capabilities = 0;
    assert(stop_capture() == size_t(-EINVAL));
    snapshot();
    assert(!data.active && data.vendor == 0x10de && data.device == 0x2d59 && data.capabilities == 15);
    assert(start_capture() == 6 && stop_capture() == 5);
    snapshot();
    assert(!data.active && data.vendor == 0x8086 && data.device == 0x1916 && !data.capabilities);
    puts("PASS hybrid GFXPERF records the NVIDIA renderer, rejects mixed captures and labels CPU recovery");
    puts("PASS graphics performance sessions, disabled clocks, buckets, concurrency, device and timeout");
}
