#include <cpu/lock.h>
#include <graphics/gpu_platform.h>
#include <graphics/perf.h>
#include <graphics/window/paint_batch.h>

namespace {
struct PciIdentity
{
    uint32_t vendor, device;
};

spin_t               lock = SPIN_INIT;
GraphicsPerfSnapshot data{};
GraphicsPerfPaintSnapshot paint_data{};
uint64_t             active_session{}, next_session{};
PciIdentity          primary{}, renderer{};
bool                 renderer_changed{};

void stop_session(uint64_t now)
{
    __atomic_store_n(&active_session, 0ULL, __ATOMIC_RELEASE);
    data.active = 0;
    data.stopped_ns = now;
}
} // namespace

GraphicsPerfStamp graphics_perf_begin(GraphicsPerfStage stage)
{
    const uint64_t session = __atomic_load_n(&active_session, __ATOMIC_ACQUIRE);
    if (!session || uint32_t(stage) >= GFXPERF_STAGE_COUNT) return {};
    const uint64_t now = gpu_now_ns();
    spin_lock(&lock);
    const bool admitted = session == active_session;
    if (admitted) ++data.stages[stage].started;
    spin_unlock(&lock);
    return admitted ? GraphicsPerfStamp{session, now} : GraphicsPerfStamp{};
}

void graphics_perf_end(GraphicsPerfStage stage, GraphicsPerfStamp stamp, uint64_t bytes, bool success)
{
    if (!stamp.session || uint32_t(stage) >= GFXPERF_STAGE_COUNT) return;
    const uint64_t now     = gpu_now_ns();
    const uint64_t elapsed = now >= stamp.started_ns ? now - stamp.started_ns : 0;
    uint32_t       bucket  = 0;
    while (bucket + 1 < GRAPHICS_PERF_BUCKETS && elapsed > (250000ULL << bucket))
        ++bucket;
    spin_lock(&lock);
    if (stamp.session == active_session)
    {
        auto &sample = data.stages[stage];
        ++sample.count;
        if (!success) ++sample.failures;
        sample.total_ns += elapsed;
        if (elapsed > sample.max_ns) sample.max_ns = elapsed;
        sample.bytes += bytes;
        ++sample.histogram[bucket];
    }
    spin_unlock(&lock);
}

void graphics_perf_cancel(GraphicsPerfStage stage, GraphicsPerfStamp stamp)
{
    if (!stamp.session || uint32_t(stage) >= GFXPERF_STAGE_COUNT) return;
    spin_lock(&lock);
    if (stamp.session == active_session && data.stages[stage].started) --data.stages[stage].started;
    spin_unlock(&lock);
}

void graphics_perf_commands(GraphicsPerfStamp stamp, uint64_t device, uint64_t cpu)
{
    if (!stamp.session) return;
    spin_lock(&lock);
    if (stamp.session == active_session)
    {
        data.device_commands += device;
        data.cpu_commands    += cpu;
    }
    spin_unlock(&lock);
}

uint64_t graphics_perf_paint_session(uint64_t owner_pid)
{
    const uint64_t session = __atomic_load_n(&active_session, __ATOMIC_ACQUIRE);
    if (!session || !owner_pid) return 0;
    spin_lock(&lock);
    const bool admitted = session == active_session && owner_pid == paint_data.owner_pid;
    spin_unlock(&lock);
    return admitted ? session : 0;
}

void graphics_perf_composed_present(GraphicsPerfStamp stamp)
{
    if (!stamp.session) return;
    spin_lock(&lock);
    if (stamp.session == active_session) ++paint_data.composed_presents;
    spin_unlock(&lock);
}

void graphics_perf_paint_published(uint64_t session, const PaintBatchCompletion *native)
{
    if (!session) return;
    spin_lock(&lock);
    if (session == active_session)
    {
        if (!native) ++paint_data.cpu_publications;
        else if (native->device_commands)
        {
            ++paint_data.native_batches;
            paint_data.seeded_batches += native->seeded;
            paint_data.partial_batches += native->partial;
            paint_data.fills += native->fills;
            paint_data.blits += native->blits;
            paint_data.composites += native->composites;
            paint_data.device_commands += native->device_commands;
        }
    }
    spin_unlock(&lock);
}

bool graphics_perf_start(uint64_t capabilities, uint64_t owner_pid)
{
    const uint64_t now = gpu_now_ns();
    spin_lock(&lock);
    if (active_session || next_session == ~uint64_t(0))
    {
        spin_unlock(&lock);
        return false;
    }
    const auto width = data.width, height = data.height;
    const auto identity = capabilities && renderer.vendor ? renderer : primary;
    data                        = {};
    data.abi_version            = GRAPHICS_PERF_ABI_VERSION;
    data.struct_size            = sizeof(data);
    data.width                  = width;
    data.height                 = height;
    data.vendor                 = identity.vendor;
    data.device                 = identity.device;
    data.capabilities           = capabilities;
    data.session                = ++next_session;
    data.started_ns             = now;
    data.active                 = 1;
    paint_data                  = {};
    paint_data.session          = data.session;
    paint_data.owner_pid        = owner_pid;
    renderer_changed            = false;
    __atomic_store_n(&active_session, data.session, __ATOMIC_RELEASE);
    spin_unlock(&lock);
    return true;
}

bool graphics_perf_stop(uint64_t capabilities, GraphicsPerfPaintSnapshot *paint)
{
    const uint64_t now = gpu_now_ns();
    spin_lock(&lock);
    const bool was_active = active_session != 0;
    const bool complete = was_active && !renderer_changed && (!renderer.vendor || data.capabilities == capabilities);
    if (paint) *paint = complete ? paint_data : GraphicsPerfPaintSnapshot{};
    if (was_active) stop_session(now);
    spin_unlock(&lock);
    return complete;
}

bool graphics_perf_enabled()
{
    return __atomic_load_n(&active_session, __ATOMIC_ACQUIRE) != 0;
}

void graphics_perf_expire(uint64_t now)
{
    spin_lock(&lock);
    // Recheck the current session under the same lock as start/stop. A newer
    // session must not be stopped using an older snapshot's deadline.
    if (active_session && now >= data.started_ns && now - data.started_ns >= 120000000000ULL) stop_session(now);
    spin_unlock(&lock);
}

void graphics_perf_snapshot(GraphicsPerfSnapshot *snapshot)
{
    if (!snapshot) return;
    spin_lock(&lock);
    *snapshot             = data;
    snapshot->abi_version = GRAPHICS_PERF_ABI_VERSION;
    snapshot->struct_size = sizeof(data);
    spin_unlock(&lock);
}

void graphics_perf_output(uint32_t width, uint32_t height, uint32_t vendor, uint32_t device, uint64_t capabilities)
{
    spin_lock(&lock);
    primary           = {vendor, device};
    data.width        = width;
    data.height       = height;
    data.vendor       = vendor;
    data.device       = device;
    data.capabilities = capabilities;
    spin_unlock(&lock);
}

void graphics_perf_set_renderer(uint32_t vendor, uint32_t device)
{
    spin_lock(&lock);
    renderer = {vendor, device};
    // Keep the capture owned by its caller until stop, even when it straddles
    // the handoff. A new capture gets the new PCI identity.
    renderer_changed |= active_session != 0;
    spin_unlock(&lock);
}
