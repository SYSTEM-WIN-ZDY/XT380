// Execute the real queue, surfaces and CPU backend with deterministic scheduling and a private-storage device.
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_driver3.h>
#include <graphics/accel2d_external.h>
#include "internal.h"
#include <mutex>
#include <thread>
#include <vector>

namespace {
thread_local unsigned lock_depth;
thread_local bool     task_context   = true;
thread_local bool     worker_context = true;
std::mutex            metadata;
std::atomic<uint64_t> clock_ns{1};
std::atomic<int>      fail_after{-1};
std::atomic<unsigned> live_allocations{0};
bool                  fail_worker;
unsigned              worker_starts;
} // namespace

extern "C" void *__real_malloc(size_t);
extern "C" void  __real_free(void *);

extern "C" void *__wrap_malloc(size_t bytes)
{
    assert(!lock_depth && task_context);
    int remaining = fail_after.load();
    if (remaining == 0) return nullptr;
    if (remaining > 0) --fail_after;
    void *result = __real_malloc(bytes);
    if (result) ++live_allocations;
    return result;
}

extern "C" void __wrap_free(void *pointer)
{
    assert(!lock_depth && task_context);
    if (pointer) --live_allocations;
    __real_free(pointer);
}

bool g2d_platform_can_run()
{
    return task_context && !lock_depth;
}

bool g2d_platform_is_worker()
{
    return worker_context;
}

void g2d_state_lock()
{
    assert(!lock_depth);
    metadata.lock();
    ++lock_depth;
}

void g2d_state_unlock()
{
    assert(lock_depth == 1);
    --lock_depth;
    metadata.unlock();
}

uint64_t g2d_platform_now()
{
    assert(!lock_depth);
    return clock_ns.load();
}

void g2d_platform_sleep(uint64_t duration)
{
    assert(g2d_platform_can_run());
    clock_ns += duration;
    std::this_thread::yield();
}

bool g2d_platform_wait_completion(uint32_t *, uint32_t, uint64_t)
{
    return false;
}

void g2d_platform_notify_completion(uint32_t *event)
{
    __atomic_fetch_add(event, 1U, __ATOMIC_RELEASE);
}


void g2d_platform_notify_worker()
{
    assert(g2d_platform_can_run());
}

G2DStatus g2d_platform_start_worker()
{
    assert(g2d_platform_can_run());
    ++worker_starts;
    return fail_worker ? G2D_NO_MEMORY : G2D_OK; // Tests pump the same service that the kernel worker runs.
}

namespace {
G2DSurface *surface(uint32_t format = G2D_RGBA8888, unsigned width = 9, unsigned height = 7)
{
    G2DSurfaceDesc desc{width, height, width * 4ULL + 12, format, G2D_ALPHA_STRAIGHT};
    G2DSurface    *result = nullptr;
    assert(g2d_surface_create(&desc, &result) == G2D_OK);
    return result;
}

G2DCommand fill(G2DSurface *dst, G2DColor color = {12, 34, 56, 200})
{
    G2DSurfaceDesc desc{};
    assert(g2d_surface_describe(dst, &desc) == G2D_OK);
    G2DCommand command{};
    command.struct_size = sizeof(command);
    command.type        = G2D_OP_FILL;
    command.dst         = dst;
    command.rect        = {0, 0, desc.width, desc.height};
    command.color       = color;
    return command;
}

G2DCommand copy(G2DSurface *dst, G2DSurface *src, bool blend = false)
{
    G2DCommand command = fill(dst);
    command.type       = blend ? G2D_OP_COMPOSITE : G2D_OP_BLIT;
    command.mode       = blend ? (uint32_t)G2D_BLEND_LEGACY_COVERAGE : (uint32_t)G2D_COPY_RGBA;
    command.src        = src;
    return command;
}

G2DFence *submit(const G2DCommand *commands, unsigned count = 1, G2DFence *dependency = nullptr)
{
    G2DFence *fence = nullptr;
    assert(g2d_submit(commands, count, dependency ? &dependency : nullptr, dependency ? 1 : 0, &fence) == G2D_OK);
    assert(fence);
    return fence;
}

G2DFenceInfo info(G2DFence *fence)
{
    G2DFenceInfo result{};
    assert(g2d_fence_info(fence, &result) == G2D_OK);
    return result;
}

void pump(G2DFence *fence, G2DStatus expected = G2D_OK)
{
    for (unsigned step = 0; step < 1000 && g2d_fence_poll(fence) == G2D_PENDING; ++step)
    {
        assert(g2d_service() != G2D_BAD_CONTEXT);
        clock_ns += 1000000;
    }
    assert(g2d_fence_poll(fence) == expected);
}

std::vector<uint8_t> pixels(G2DSurface *target)
{
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_OK);
    std::vector<uint8_t> result((size_t)map.view.bytes);
    std::memcpy(result.data(), map.view.pixels, result.size());
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    return result;
}

void cpu_fill(G2DSurface *target, G2DColor color)
{
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_WRITE, &map) == G2D_OK);
    G2DRect rect{0, 0, map.view.desc.width, map.view.desc.height};
    assert(g2d_fill_rect(&map.view, &rect, color) == G2D_OK);
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
}

// Device storage is physically distinct in the host model. No CPU address survives upload/download.
struct DeviceSurface
{
    G2DSurfaceView view;
};

struct FakeDevice
{
    unsigned live{}, queries{}, uploads{}, downloads{}, submits{}, polls{}, quiesces{};
    unsigned polls_until_ready{2};
    bool     active{}, fail_create{}, fail_upload{}, fail_download{}, reject{}, hang{}, fail_poll{}, fail_quiesce{};
    bool     only_rgba{}, reject_legacy{}, mutate_early{};
    bool     reentry_checked{}, lose_upload{};
    unsigned fail_download_at{}, batch_count{}, native_submits{};
    const G2DDriverOperation *batch{};
    G2DDriverFence            ticket{};
    G2DDriverOperation        operation{};
    G2DStatus                 present_result{G2D_OK};
    unsigned                  presents{};
    unsigned                  region_uploads{}, region_batches{}, damage_presents{};
    bool                      fail_second_region{};
    G2DRect                   last_upload_region{}, last_present_damage{}, first_batch_copy{};
    std::vector<uint8_t>      scanout;

    static FakeDevice &get(void *context)
    {
        assert(g2d_platform_can_run());
        return *(FakeDevice *)context;
    }

    static G2DStatus query(void *context, const G2DCommand *command)
    {
        auto &self = get(context);
        ++self.queries;
        G2DSurfaceDesc desc{};
        assert(g2d_surface_describe(command->dst, &desc) == G2D_OK);
        if ((self.only_rgba && desc.format != G2D_RGBA8888) ||
            (self.reject_legacy && command->type == G2D_OP_COMPOSITE && command->mode != G2D_BLEND_SOURCE_OVER))
            return G2D_UNSUPPORTED;
        return G2D_OK;
    }

    static G2DStatus create(void *context, const G2DSurfaceDesc *desc, void **object)
    {
        auto &self = get(context);
        *object    = nullptr;
        if (self.fail_create) return G2D_NO_MEMORY;
        auto *result = (DeviceSurface *)std::malloc(sizeof(DeviceSurface));
        if (!result) return G2D_NO_MEMORY;
        void *data = std::malloc((size_t)(desc->stride_bytes * desc->height));
        if (!data)
        {
            std::free(result);
            return G2D_NO_MEMORY;
        }
        assert(g2d_surface_wrap(&result->view, desc, data, desc->stride_bytes * desc->height, G2D_ACCESS_READ_WRITE) ==
               G2D_OK);
        ++self.live;
        *object = result;
        return G2D_OK;
    }

    static void release(void *context, void *object)
    {
        auto &self = get(context);
        assert(!self.active && self.live);
        auto *resource = (DeviceSurface *)object;
        std::free(resource->view.pixels);
        std::free(resource);
        --self.live;
    }

    static G2DStatus upload(void *context, void *object, const G2DSurfaceView *host)
    {
        auto &self = get(context);
        assert(!self.active && host->access == G2D_ACCESS_READ);
        ++self.uploads;
        auto *resource = (DeviceSurface *)object;
        assert(resource->view.pixels != host->pixels);
        if (self.fail_upload) return G2D_NO_MEMORY;
        if (self.lose_upload)
        {
            self.active = true;
            return G2D_DEVICE_LOST;
        }
        std::memcpy(resource->view.pixels, host->pixels, (size_t)host->bytes);
        return G2D_OK;
    }

    static G2DStatus upload_region(void *context, void *object, const G2DSurfaceView *host, const G2DRect *region)
    {
        auto &self = get(context);
        assert(!self.active && host->access == G2D_ACCESS_READ && region);
        ++self.region_uploads;
        self.last_upload_region = *region;
        if (self.fail_upload) return G2D_NO_MEMORY;
        auto &destination = static_cast<DeviceSurface *>(object)->view;
        return g2d_blit(&destination, region->x, region->y, host, region, G2D_COPY_RGBA, 0);
    }

    static G2DStatus upload_regions(void *context, void *object, const G2DSurfaceView *host, const G2DRect *regions,
                                    uint32_t count)
    {
        auto &self = get(context);
        assert(!self.active && host->access == G2D_ACCESS_READ && regions && count && count <= G2D_UPLOAD_MAX_REGIONS);
        ++self.region_batches;
        auto &destination = static_cast<DeviceSurface *>(object)->view;
        for (uint32_t i = 0; i < count; ++i)
        {
            if (i == 1 && self.fail_second_region) return G2D_NO_MEMORY;
            const auto &rect = regions[i];
            assert(g2d_blit(&destination, rect.x, rect.y, host, &rect, G2D_COPY_RGBA, 0) == G2D_OK);
        }
        return G2D_OK;
    }

    static G2DStatus download(void *context, void *object, const G2DRect *rect, G2DSurfaceView *staging)
    {
        auto &self = get(context);
        assert(!self.active && staging->desc.stride_bytes == staging->desc.width * 4);
        ++self.downloads;
        if (self.fail_download || self.downloads == self.fail_download_at)
        {
            std::memset(staging->pixels, 0xcd, (size_t)staging->bytes / 2);
            return G2D_DEVICE_LOST;
        }
        return g2d_blit(staging, 0, 0, &((DeviceSurface *)object)->view, rect, G2D_COPY_RGBA, 0);
    }

    static G2DStatus execute(const G2DDriverOperation &command)
    {
        G2DOperation op{command.type,
                        command.mode,
                        &((DeviceSurface *)command.dst)->view,
                        command.src ? &((DeviceSurface *)command.src)->view : nullptr,
                        command.rect,
                        command.dst_x,
                        command.dst_y,
                        command.color,
                        command.alpha_threshold};
        return g2d_execute(&op);
    }

    static G2DStatus enqueue(void *context, const G2DDriverOperation *command, G2DDriverFence ticket)
    {
        auto &self = get(context);
        assert(!self.active && ticket.device_generation && ticket.sequence);
        // Driver reentry cannot recursively execute work or unregister its own callbacks.
        assert(g2d_service() == G2D_BUSY);
        assert(g2d_unregister_driver(context) == G2D_BUSY);
        self.reentry_checked = true;
        ++self.submits;
        if (self.reject) return G2D_BUSY;
        self.ticket    = ticket;
        self.operation = *command;
        self.batch     = nullptr;
        self.polls     = 0;
        self.active    = true;
        if (self.mutate_early)
        {
            assert(execute(self.operation) == G2D_OK);
            auto &view = ((DeviceSurface *)command->dst)->view;
            // Simulate partially completed hardware commands, distinct from the CPU shadow.
            std::memset((uint8_t *)view.pixels + view.desc.stride_bytes, 0x91, 4);
        }
        return G2D_PENDING;
    }

    static G2DStatus enqueue_batch(void *context, const G2DDriverOperation *commands, uint32_t count,
                                   G2DDriverFence ticket)
    {
        auto &self = get(context);
        assert(!self.active && count && ticket.sequence && ticket.device_generation);
        assert(g2d_trim_device_cache() == G2D_BUSY);
        ++self.native_submits;
        if (self.reject) return G2D_BUSY;
        self.first_batch_copy = commands[0].type == G2D_OP_BLIT && commands[0].mode == G2D_COPY_RGBA
                                    ? commands[0].rect
                                    : G2DRect{};
        self.ticket      = ticket;
        self.batch       = commands;
        self.batch_count = count;
        self.polls       = 0;
        self.active      = true;
        if (self.mutate_early) assert(execute(commands[0]) == G2D_OK);
        return G2D_PENDING;
    }

    static G2DStatus poll(void *context, G2DDriverFence ticket)
    {
        auto &self = get(context);
        assert(self.active && ticket.device_generation == self.ticket.device_generation &&
               ticket.sequence == self.ticket.sequence);
        ++self.polls;
        if (self.fail_poll) return G2D_DEVICE_LOST;
        if (self.hang || self.polls < self.polls_until_ready) return G2D_PENDING;
        if (self.batch)
        {
            for (unsigned i = self.mutate_early ? 1U : 0U; i < self.batch_count; ++i)
                assert(execute(self.batch[i]) == G2D_OK);
        }
        else if (!self.mutate_early)
            assert(execute(self.operation) == G2D_OK);
        self.active = false;
        return G2D_OK;
    }

    static G2DStatus quiesce(void *context)
    {
        auto &self = get(context);
        ++self.quiesces;
        if (self.fail_quiesce) return G2D_DEVICE_LOST;
        self.active = false;
        return G2D_OK;
    }

    static G2DStatus present(void *context, void *object, const G2DSurfaceDesc *desc)
    {
        auto &self = get(context);
        assert(!self.active && object && desc);
        assert(g2d_service() == G2D_BUSY && g2d_trim_device_cache() == G2D_BUSY);
        ++self.presents;
        if (self.present_result != G2D_OK)
        {
            // A retryable display refusal does not retain the source.
            self.active = self.present_result != G2D_BUSY;
            return self.present_result;
        }
        auto &view  = static_cast<DeviceSurface *>(object)->view;
        auto *bytes = static_cast<const uint8_t *>(view.pixels);
        self.scanout.assign(bytes, bytes + view.bytes);
        return G2D_OK;
    }

    static G2DStatus present_damage(void *context, void *object, const G2DSurfaceDesc *desc,
                                    const G2DRect *damage)
    {
        auto &self = get(context);
        assert(damage);
        ++self.damage_presents;
        self.last_present_damage = *damage;
        return present(context, object, desc);
    }

    G2DDriverOps ops()
    {
        return {G2D_DRIVER_ABI_VERSION,
                sizeof(G2DDriverOps),
                query,
                create,
                release,
                upload,
                download,
                enqueue,
                poll,
                quiesce};
    }

    void install(uint64_t caps = G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE)
    {
        G2DDriverDesc desc{G2D_DRIVER_ABI_VERSION, sizeof(G2DDriverDesc), "deterministic-test-device", caps};
        G2DDriverOps  callbacks = ops();
        assert(g2d_register_driver(&desc, &callbacks, this) == G2D_OK);
        // Both inputs live on this stack. The framework must have copied all metadata and callbacks.
        callbacks = {};
        desc      = {};
    }

    void remove()
    {
        assert(g2d_unregister_driver(this) == G2D_OK);
        assert(!live && !active);
    }

    void install_native(bool damage_aware = false, bool region_lists = false, uint64_t extra_caps = 0)
    {
        G2DDriverDesc desc{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverDesc), "native-test-device",
                           G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE | extra_caps};
        G2DDriverOps3 callbacks{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverOps3), ops(), enqueue_batch,
                                damage_aware ? upload_region : nullptr, region_lists ? upload_regions : nullptr};
        assert(g2d_register_driver3(&desc, &callbacks, this) == G2D_OK);
    }
};

G2DFence *frame(const G2DCommand *commands, unsigned count)
{
    G2DFence *result{};
    assert(g2d_submit_frame(commands, count, nullptr, 0, &result) == G2D_OK && result);
    return result;
}

void test_joint_driver_and_display_registration()
{
    FakeDevice device;
    constexpr uint64_t drawing = G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE;
    const G2DDriverDesc desc{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverDesc), "native-test-device", drawing};
    G2DDisplayRegionOps display{
        {G2D_DISPLAY_ABI_VERSION + 1, sizeof(display), FakeDevice::present, FakeDevice::present_damage},
        [](void *context, void *object, const G2DSurfaceDesc *layout, const G2DRect *regions, uint32_t count) {
            assert(count == 1);
            return FakeDevice::present_damage(context, object, layout, regions);
        }};
    G2DDriverDisplayOps3 tables{
        {G2D_DRIVER_ABI_VERSION_3, sizeof(tables), device.ops(), FakeDevice::enqueue_batch, nullptr, nullptr},
        &display.display};
    assert(g2d_register_driver3(&desc, &tables.driver, &device) == G2D_UNSUPPORTED);
    assert(!g2d_driver_capabilities());
    display.display.abi_version = G2D_DISPLAY_ABI_VERSION;
    display.display.present = nullptr;
    assert(g2d_register_driver3(&desc, &tables.driver, &device) == G2D_INVALID);
    assert(!g2d_driver_capabilities());
    display.display.present = FakeDevice::present;
    assert(g2d_register_driver3(&desc, &tables.driver, &device) == G2D_OK);
    assert(g2d_driver_capabilities() == (drawing | G2D_CAP_PRESENT_REGIONS));
    display = {};
    tables  = {};

    auto *target = surface();
    cpu_fill(target, {15, 35, 85, 255});
    G2DFence *shown{};
    assert(g2d_submit_present(target, nullptr, 0, &shown) == G2D_OK);
    pump(shown);
    assert(device.presents == 1 && device.scanout == pixels(target));
    g2d_fence_release(shown);
    device.remove();
    g2d_surface_release(target);
}

void test_display_residency_ownership_and_quarantine()
{
    G2DSurface *target = surface();
    assert(g2d_driver_capabilities() == 0 && g2d_present_surface(target) == G2D_UNSUPPORTED);
    FakeDevice device;
    device.install_native();
    assert(g2d_driver_capabilities() == (G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE));
    assert(g2d_present_surface(target) == G2D_UNSUPPORTED);
    G2DDisplayOps ops{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
    assert(g2d_register_display(nullptr, &ops) == G2D_INVALID);
    assert(g2d_register_display(&device, &ops) == G2D_OK);
    assert(g2d_register_display(&device, &ops) == G2D_BUSY);
    ops = {}; // Registered table is copied.
    cpu_fill(target, {15, 25, 35, 255});
    auto          expected = pixels(target);
    G2DSurfaceMap lease{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &lease) == G2D_OK);
    assert(g2d_present_surface(target) == G2D_BUSY && device.presents == 0);
    assert(g2d_cpu_end(&lease, nullptr) == G2D_OK);
    assert(g2d_present_surface(target) == G2D_OK && device.scanout == expected && device.uploads == 1);
    assert(g2d_present_surface(target) == G2D_OK && device.scanout == expected && device.uploads == 1);
    G2DCommand command = fill(target);
    G2DFence  *fence   = frame(&command, 1);
    assert(g2d_present_surface(target) == G2D_BUSY && device.presents == 2);
    pump(fence);
    g2d_fence_release(fence);
    assert(g2d_present_surface(target) == G2D_OK && device.scanout == pixels(target) && device.uploads == 1);
    expected = device.scanout;
    assert(g2d_trim_device_cache() == G2D_OK && !device.live && device.scanout == expected);
    cpu_fill(target, {80, 40, 20, 255});
    assert(g2d_present_surface(target) == G2D_OK && device.uploads == 2);
    auto checkpoint       = pixels(target);
    device.present_result = G2D_DEVICE_LOST;
    device.fail_quiesce   = true;
    assert(g2d_present_surface(target) == G2D_DEVICE_LOST);
    assert(device.live == 1 && device.active && !g2d_driver_capabilities());
    assert(g2d_trim_device_cache() == G2D_BUSY && pixels(target) == checkpoint);
    assert(g2d_present_surface(target) == G2D_DEVICE_LOST);
    // Ordinary CPU work may proceed, but must not evict GPU objects quarantined by display.
    fence = frame(&command, 1);
    pump(fence);
    assert(info(fence).cpu_commands == 1 && device.live == 1);
    g2d_fence_release(fence);
    assert(g2d_unregister_driver(&device) == G2D_DEVICE_LOST && device.live == 1);
    device.fail_quiesce = false;
    device.remove();
    assert(!g2d_driver_capabilities());
    g2d_surface_release(target);
}

void test_legacy_callback_table_sizes()
{
    // Model modules compiled before the optional tail callbacks existed. These
    // objects end at the old ABI boundary, so ASan also catches a tail read.
    struct LegacyDriver3
    {
        uint32_t abi_version, struct_size;
        G2DDriverOps single;
        decltype(G2DDriverOps3::submit_batch) submit_batch;
    };
    struct LegacyDisplay
    {
        uint32_t abi_version, struct_size;
        decltype(G2DDisplayOps::present) present;
    };
    static_assert(sizeof(LegacyDriver3) == __builtin_offsetof(G2DDriverOps3, upload_region));
    static_assert(sizeof(LegacyDisplay) == __builtin_offsetof(G2DDisplayOps, present_damage));

    FakeDevice device;
    auto *target = surface();
    const G2DDriverDesc desc{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverDesc), "legacy-native-test-device",
                             G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE};
    const LegacyDriver3 callbacks{G2D_DRIVER_ABI_VERSION_3, sizeof(LegacyDriver3), device.ops(),
                                    FakeDevice::enqueue_batch};
    assert(g2d_register_driver3(&desc, reinterpret_cast<const G2DDriverOps3 *>(&callbacks), &device) == G2D_OK);
    const LegacyDisplay display{G2D_DISPLAY_ABI_VERSION, sizeof(LegacyDisplay), FakeDevice::present};
    assert(g2d_register_display(&device, reinterpret_cast<const G2DDisplayOps *>(&display)) == G2D_OK);

    cpu_fill(target, {18, 28, 38, 255});
    assert(g2d_present_surface(target) == G2D_OK);
    const G2DRect changed{2, 1, 3, 4};
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_WRITE, &map) == G2D_OK);
    assert(g2d_fill_rect(&map.view, &changed, {71, 81, 91, 255}) == G2D_OK);
    assert(g2d_cpu_end(&map, &changed) == G2D_OK);
    assert(g2d_present_surface(target) == G2D_OK);
    assert(device.uploads == 2 && device.presents == 2 && !device.region_uploads && !device.damage_presents);
    assert(device.scanout == pixels(target));
    device.remove();
    g2d_surface_release(target);
}

void test_region_upload_and_display_damage()
{
    FakeDevice  device;
    G2DSurface *target = surface();
    device.install_native(true);
    const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present,
                                FakeDevice::present_damage};
    assert(g2d_register_display(&device, &display) == G2D_OK);

    cpu_fill(target, {18, 28, 38, 255});
    assert(g2d_present_surface(target) == G2D_OK);
    const G2DRect full{0, 0, 9, 7};
    assert(device.uploads == 1 && !device.region_uploads && device.damage_presents == 1);
    assert(device.last_present_damage.x == full.x && device.last_present_damage.y == full.y &&
           device.last_present_damage.width == full.width && device.last_present_damage.height == full.height);

    const G2DRect changed{2, 1, 3, 4};
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_WRITE, &map) == G2D_OK);
    assert(g2d_fill_rect(&map.view, &changed, {71, 81, 91, 255}) == G2D_OK);
    assert(g2d_cpu_end(&map, &changed) == G2D_OK);
    assert(g2d_present_surface(target) == G2D_OK);
    assert(device.region_uploads == 1 && device.last_upload_region.x == changed.x &&
           device.last_upload_region.y == changed.y && device.last_upload_region.width == changed.width &&
           device.last_upload_region.height == changed.height);
    assert(device.damage_presents == 2 && device.last_present_damage.x == changed.x &&
           device.last_present_damage.y == changed.y && device.last_present_damage.width == changed.width &&
           device.last_present_damage.height == changed.height);
    assert(device.scanout == pixels(target));

    for (uint32_t index = 0; index < kG2DSurfaceDamageHistory + 1; ++index)
    {
        const G2DRect update{int32_t(index % 9), int32_t(index % 7), 1, 1};
        assert(g2d_cpu_begin(target, G2D_ACCESS_WRITE, &map) == G2D_OK);
        assert(g2d_fill_rect(&map.view, &update, {uint8_t(index), 37, 47, 255}) == G2D_OK);
        assert(g2d_cpu_end(&map, &update) == G2D_OK);
    }
    assert(g2d_present_surface(target) == G2D_OK);
    assert(device.uploads == 2 && device.region_uploads == 1 && device.damage_presents == 3);
    assert(device.last_present_damage.x == full.x && device.last_present_damage.y == full.y &&
           device.last_present_damage.width == full.width && device.last_present_damage.height == full.height);
    assert(device.scanout == pixels(target));

    assert(g2d_cpu_begin(target, G2D_ACCESS_WRITE, &map) == G2D_OK);
    assert(g2d_fill_rect(&map.view, &changed, {34, 71, 93, 255}) == G2D_OK);
    assert(g2d_cpu_end(&map, &changed) == G2D_OK);
    device.present_result = G2D_BUSY;
    assert(g2d_present_surface(target) == G2D_BUSY && device.damage_presents == 4);
    assert(device.last_present_damage.width == changed.width && device.last_present_damage.height == changed.height);
    // An older callback can change its private output before returning BUSY.
    device.scanout[0] ^= 0xff;
    device.present_result = G2D_OK;
    assert(g2d_present_surface(target) == G2D_OK && device.damage_presents == 5);
    assert(device.last_present_damage.x == full.x && device.last_present_damage.y == full.y &&
           device.last_present_damage.width == full.width && device.last_present_damage.height == full.height);
    assert(device.scanout == pixels(target));

    assert(g2d_unregister_driver(&device) == G2D_OK);
    assert(!device.live && !device.active);
    g2d_surface_release(target);
}

void test_resident_sparse_upload()
{
    FakeDevice device;
    auto *target = surface();
    device.install_native(true, true);
    const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
    assert(g2d_register_display(&device, &display) == G2D_OK);
    cpu_fill(target, {20, 30, 40, 255});
    assert(g2d_present_surface(target) == G2D_OK && device.uploads == 1);

    constexpr G2DRect regions[]{{0, 0, 2, 1}, {7, 6, 2, 1}};
    const auto write = [&](uint8_t value) {
        for (const auto &rect : regions)
        {
            G2DSurfaceMap map{};
            assert(g2d_cpu_begin(target, G2D_ACCESS_WRITE, &map) == G2D_OK);
            assert(g2d_fill_rect(&map.view, &rect, {value, 91, 81, 255}) == G2D_OK);
            assert(g2d_cpu_end(&map, &rect) == G2D_OK);
            value += 13;
        }
    };
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    write(63);
    assert(g2d_present_surface(target) == G2D_OK);
    assert(device.region_batches == 1 && !device.region_uploads && device.uploads == 1);
    assert(device.scanout == pixels(target));
    assert(g2d_device_stats(&after) == G2D_OK && after.uploads - before.uploads == 1);
    assert(after.upload_bytes - before.upload_bytes == 16 && !device.downloads);

    const auto visible = device.scanout;
    before = after;
    write(117);
    device.fail_second_region = true;
    assert(g2d_present_surface(target) == G2D_NO_MEMORY && device.region_batches == 2);
    assert(device.scanout == visible && device.presents == 2);
    assert(g2d_device_stats(&after) == G2D_OK && after.uploads == before.uploads &&
           after.upload_bytes == before.upload_bytes);
    device.fail_second_region = false;
    assert(g2d_present_surface(target) == G2D_OK && device.uploads == 2 && device.region_batches == 2);
    assert(device.scanout == pixels(target) && !device.downloads);
    device.remove();

    // A module compiled with the previous ABI 3 tail still sees the whole
    // bounding rectangle for the same pair of writes.
    struct LegacyRegionDriver3
    {
        uint32_t abi_version, struct_size;
        G2DDriverOps single;
        decltype(G2DDriverOps3::submit_batch) submit_batch;
        decltype(G2DDriverOps3::upload_region) upload_region;
    };
    static_assert(sizeof(LegacyRegionDriver3) == __builtin_offsetof(G2DDriverOps3, upload_regions));
    FakeDevice legacy;
    const G2DDriverDesc desc{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverDesc), "single-region-test-device",
                             G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE};
    const LegacyRegionDriver3 callbacks{G2D_DRIVER_ABI_VERSION_3, sizeof(LegacyRegionDriver3), legacy.ops(),
                                         FakeDevice::enqueue_batch, FakeDevice::upload_region};
    assert(g2d_register_driver3(&desc, reinterpret_cast<const G2DDriverOps3 *>(&callbacks), &legacy) == G2D_OK);
    assert(g2d_register_display(&legacy, &display) == G2D_OK);
    assert(g2d_present_surface(target) == G2D_OK && legacy.uploads == 1);
    assert(g2d_device_stats(&before) == G2D_OK);
    write(204);
    assert(g2d_present_surface(target) == G2D_OK && legacy.region_uploads == 1 && !legacy.region_batches);
    assert(g2d_device_stats(&after) == G2D_OK && after.upload_bytes - before.upload_bytes == 252);
    assert(legacy.scanout == pixels(target) && !legacy.downloads);
    legacy.remove();
    g2d_surface_release(target);
    std::puts("Sparse resident upload: 16 instead of 252 bytes, one batch, failed prefix forces complete retry");
}

void test_display_damage_switches_source()
{
    FakeDevice device;
    auto *first = surface(), *second = surface();
    device.install_native(true);
    const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present,
                                FakeDevice::present_damage};
    assert(g2d_register_display(&device, &display) == G2D_OK);
    cpu_fill(first, {18, 28, 38, 255});
    cpu_fill(second, {91, 81, 71, 255});
    assert(g2d_present_surface(first) == G2D_OK);

    const G2DRect changed{2, 1, 3, 4};
    auto change_first = [&]() {
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(first, G2D_ACCESS_WRITE, &map) == G2D_OK);
        assert(g2d_fill_rect(&map.view, &changed, {61, 51, 41, 255}) == G2D_OK);
        assert(g2d_cpu_end(&map, &changed) == G2D_OK);
    };
    change_first();
    assert(g2d_present_surface(second) == G2D_OK);
    assert(g2d_present_surface(first) == G2D_OK);
    assert(device.last_present_damage.x == 0 && device.last_present_damage.y == 0 &&
           device.last_present_damage.width == 9 && device.last_present_damage.height == 7);
    assert(device.scanout == pixels(first));

    change_first();
    assert(g2d_present_surface(first) == G2D_OK);
    assert(device.last_present_damage.x == changed.x && device.last_present_damage.y == changed.y &&
           device.last_present_damage.width == changed.width && device.last_present_damage.height == changed.height);
    // Trimming may free and later reuse the resident address. Its display
    // identity must be cleared before the cache node is reclaimed.
    assert(g2d_trim_device_cache() == G2D_OK);
    assert(g2d_present_surface(first) == G2D_OK);
    assert(device.last_present_damage.width == 9 && device.last_present_damage.height == 7);
    assert(device.scanout == pixels(first));
    device.remove();
    g2d_surface_release(first);
    g2d_surface_release(second);
}

G2DFence *present(G2DSurface *target, G2DFence *dependency = nullptr)
{
    G2DFence *result = nullptr;
    assert(g2d_submit_present(target, dependency ? &dependency : nullptr, dependency ? 1 : 0, &result) == G2D_OK);
    assert(result);
    return result;
}

void test_display_admission_during_external_render()
{
    FakeDevice device;
    device.install_native();
    auto *target = surface();
    cpu_fill(target, {23, 45, 67, 255});
    G2DFence *shown = nullptr;
    assert(g2d_submit_present(target, nullptr, 0, &shown) == G2D_UNSUPPORTED && !shown);
    const G2DDisplayOps ops{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
    assert(g2d_register_display(&device, &ops) == G2D_OK);

    // Hold the executor inside a synchronous render callback while a producer
    // queues an already composed scene and another paint arrives behind it.
    auto *gate = new std::atomic<unsigned>{0};
    auto render = [](void *opaque) {
        auto &phase = *static_cast<std::atomic<unsigned> *>(opaque);
        phase.store(1);
        while (phase.load() == 1) std::this_thread::yield();
        return G2D_OK;
    };
    auto release = [](void *opaque) { delete static_cast<std::atomic<unsigned> *>(opaque); };
    G2DFence *prior = nullptr;
    assert(g2d_submit_external(render, gate, release, &prior) == G2D_OK);
    std::thread worker([] { assert(g2d_service() == G2D_PENDING); });
    while (!gate->load()) std::this_thread::yield();
    assert(g2d_present_surface(target) == G2D_BUSY);
    assert(g2d_submit_present(target, nullptr, 0, &shown) == G2D_OK && shown);
    assert(g2d_unregister_driver(&device) == G2D_BUSY);
    auto paint = fill(target, {91, 81, 71, 255});
    G2DFence *later = frame(&paint, 1);
    assert(!device.presents && g2d_fence_poll(shown) == G2D_PENDING);
    gate->store(2);
    worker.join();
    assert(g2d_fence_poll(prior) == G2D_OK && !device.presents);
    pump(shown);
    assert(device.presents == 1 && device.scanout[0] == 23 && g2d_fence_poll(later) == G2D_PENDING);
    pump(later);
    assert(pixels(target)[0] == 91 && device.scanout[0] == 23);
    g2d_fence_release(prior);
    g2d_fence_release(shown);
    g2d_fence_release(later);
    device.remove();
    assert(g2d_submit_present(target, nullptr, 0, &shown) == G2D_UNSUPPORTED && !shown);
    g2d_surface_release(target);
}

void test_queued_display_order_lifetime_and_worker()
{
    FakeDevice device;
    device.install_native();
    G2DDisplayOps ops{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
    assert(g2d_register_display(&device, &ops) == G2D_OK);
    auto     *target = surface();
    auto      red = fill(target, {191, 31, 61, 0}), green = fill(target, {11, 201, 21, 255});
    G2DFence *first = frame(&red, 1), *shown = present(target, first), *next = frame(&green, 1);
    worker_context = false;
    assert(g2d_service() == G2D_BUSY && device.submits == 0 && device.presents == 0);
    assert(g2d_fence_wait(shown, 10000) == G2D_TIMED_OUT && device.presents == 0);
    worker_context = true;
    pump(shown);
    assert(g2d_fence_poll(first) == G2D_OK && g2d_fence_poll(next) == G2D_PENDING);
    assert(device.presents == 1 && device.scanout[0] == 191 && device.scanout[1] == 31 && device.scanout[3] == 0);
    assert(info(shown).command_count == 0 && !info(shown).cpu_commands && !info(shown).device_commands);
    assert(g2d_fence_cancel(shown) == G2D_OK && device.uploads == 1);
    pump(next);
    assert(pixels(target)[1] == 201 && device.scanout[1] == 31 && device.uploads == 1);
    g2d_fence_release(first);
    g2d_fence_release(shown);
    g2d_fence_release(next);
    G2DSurfaceMap lease{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &lease) == G2D_OK);
    G2DFence *rejected = nullptr;
    assert(g2d_submit_present(target, nullptr, 0, &rejected) == G2D_BUSY && !rejected);
    assert(g2d_cpu_end(&lease, nullptr) == G2D_OK);
    // Drop every caller-owned reference before execution. Queue and residency own all lifetimes.
    shown = present(target);
    g2d_fence_release(shown);
    g2d_surface_release(target);
    G2DQueueStats stats{};
    do
    {
        g2d_service();
        g2d_queue_stats(&stats);
    } while (stats.queued_batches);
    assert(device.presents == 2 && device.scanout[1] == 201);
    assert(g2d_trim_device_cache() == G2D_OK && device.live == 0 && device.scanout[1] == 201);
    device.remove();
}

void test_queued_display_cancel_dependency_replacement_and_allocations()
{
    FakeDevice device;
    device.install_native();
    G2DDisplayOps ops{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
    assert(g2d_register_display(&device, &ops) == G2D_OK);
    auto *target     = surface();
    auto  command    = fill(target);
    auto *dependency = frame(&command, 1);
    for (int failure = 0; failure < 3; ++failure)
    {
        unsigned before = live_allocations;
        fail_after      = failure;
        G2DFence *rejected{};
        assert(g2d_submit_present(target, &dependency, 1, &rejected) == G2D_NO_MEMORY && !rejected);
        fail_after = -1;
        assert(live_allocations == before);
    }
    auto *shown = present(target, dependency);
    assert(g2d_fence_cancel(dependency) == G2D_OK);
    pump(shown, G2D_DEPENDENCY_FAILED);
    assert(device.presents == 0);
    g2d_fence_release(dependency);
    g2d_fence_release(shown);
    shown = present(target);
    assert(g2d_fence_cancel(shown) == G2D_OK);
    pump(shown, G2D_CANCELLED);
    assert(device.presents == 0 && device.live == 0);
    g2d_fence_release(shown);
    // Never dispatch a queued display to a newly registered renderer or an unloaded context.
    shown = present(target);
    device.remove();
    device.install_native();
    assert(g2d_register_display(&device, &ops) == G2D_OK);
    pump(shown, G2D_DEVICE_LOST);
    assert(device.presents == 0 && device.live == 0);
    g2d_fence_release(shown);
    std::vector<G2DFence *> queue;
    for (unsigned i = 0; i < G2D_MAX_QUEUED_BATCHES; ++i)
        queue.push_back(present(target));
    G2DFence *rejected{};
    assert(g2d_submit_present(target, nullptr, 0, &rejected) == G2D_BUSY && !rejected);
    for (auto *fence : queue)
    {
        assert(g2d_fence_cancel(fence) == G2D_OK);
        pump(fence, G2D_CANCELLED);
        g2d_fence_release(fence);
    }
    device.remove();
    g2d_surface_release(target);
}

void test_queued_display_fault_keeps_reservation_until_quiesce()
{
    FakeDevice device;
    device.install_native();
    G2DDisplayOps ops{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
    assert(g2d_register_display(&device, &ops) == G2D_OK);
    auto *target = surface();
    cpu_fill(target, {21, 41, 81, 128});
    const auto checkpoint = pixels(target);
    device.present_result = G2D_DEVICE_LOST;
    device.fail_quiesce   = true;
    auto *shown           = present(target);
    g2d_service();
    assert(info(shown).state == G2D_FENCE_QUIESCING && device.active && !g2d_driver_capabilities());
    assert(g2d_fence_cancel(shown) == G2D_BUSY && g2d_trim_device_cache() == G2D_BUSY);
    g2d_service();
    assert(device.quiesces == 1 && device.live == 1 && g2d_fence_poll(shown) == G2D_PENDING);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_BUSY);
    assert(g2d_fence_wait(shown, 10000) == G2D_TIMED_OUT && device.live == 1);
    device.fail_quiesce  = false;
    clock_ns            += 10000000;
    pump(shown, G2D_DEVICE_LOST);
    assert(!device.active && !device.live && pixels(target) == checkpoint);
    assert(info(shown).device_status == G2D_DEVICE_LOST && !info(shown).cpu_commands);
    g2d_fence_release(shown);
    device.remove();
    g2d_surface_release(target);
}

void test_native_preparation_fault_quiesces_before_cpu_replay()
{
    G2DQueueStats before{}, after{};
    assert(g2d_queue_stats(&before) == G2D_OK);
    G2DSurface *target = surface();
    cpu_fill(target, {1, 2, 3, 255});
    auto       checkpoint = pixels(target);
    FakeDevice device;
    device.install_native();
    device.lose_upload  = true;
    device.fail_quiesce = true;
    G2DCommand command  = fill(target);
    G2DFence  *fence    = frame(&command, 1);
    g2d_service();
    assert(!device.native_submits && device.active && device.live == 1);
    assert(info(fence).state == G2D_FENCE_QUIESCING && !g2d_driver_capabilities());
    g2d_service();
    assert(device.quiesces && g2d_fence_poll(fence) == G2D_PENDING && device.live == 1);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_BUSY);
    assert(g2d_trim_device_cache() == G2D_BUSY);
    device.fail_quiesce = false;
    pump(fence);
    assert(info(fence).cpu_commands == 1 && !info(fence).device_commands && !device.live);
    assert(pixels(target) != checkpoint);
    assert(g2d_queue_stats(&after) == G2D_OK && after.fallbacks == before.fallbacks + 1);
    g2d_fence_release(fence);
    device.remove();
    g2d_surface_release(target);
}

void test_native_frame_residency_and_cpu_invalidation()
{
    G2DSurface *source = surface(), *target = surface(), *reference = surface();
    cpu_fill(source, {160, 80, 20, 128});
    G2DCommand commands[] = {fill(reference, {30, 60, 90, 180}), copy(reference, source, true),
                             copy(reference, reference)};
    commands[2].rect      = {0, 0, 7, 5};
    commands[2].dst_x     = 1;
    commands[2].dst_y     = 1;
    G2DFence *golden      = frame(commands, 3);
    pump(golden);
    auto expected = pixels(reference);
    g2d_fence_release(golden);
    for (auto &command : commands)
    {
        if (command.dst == reference) command.dst = target;
        if (command.src == reference) command.src = target;
    }
    FakeDevice device;
    device.install_native();
    G2DFence *fence = frame(commands, 3);
    g2d_service();
    assert(g2d_fence_cancel(fence) == G2D_BUSY);
    assert(g2d_trim_device_cache() == G2D_BUSY);
    pump(fence);
    assert(info(fence).device_commands == 3 && !info(fence).cpu_commands);
    assert(pixels(target) == expected && device.live == 2 && device.uploads == 2);
    assert(g2d_surface_content_version(target) == 2);
    g2d_fence_release(fence);
    fence = frame(commands, 3);
    pump(fence);
    assert(device.native_submits == 2 && device.uploads == 2 && pixels(target) == expected);
    g2d_fence_release(fence);
    cpu_fill(source, {77, 55, 33, 255});
    auto command = copy(target, source);
    fence        = frame(&command, 1);
    pump(fence);
    assert(device.uploads == 3 && pixels(target)[0] == 77);
    g2d_fence_release(fence);
    G2DDeviceStats stats{};
    assert(g2d_device_stats(&stats) == G2D_OK && stats.resident_surfaces == 2 && stats.cache_hits >= 3);
    g2d_surface_release(source);
    g2d_surface_release(target);
    g2d_surface_release(reference);
    assert(g2d_trim_device_cache() == G2D_OK && !device.live);
    device.remove();
}

void test_native_frame_recovery_and_cancellation()
{
    for (unsigned fault = 0; fault < 5; ++fault)
    {
        G2DSurface *a = surface(), *b = surface(), *ra = surface(), *rb = surface();
        cpu_fill(a, {80, 40, 20, 128});
        cpu_fill(ra, {80, 40, 20, 128});
        G2DCommand commands[] = {copy(rb, ra, true), fill(ra, {99, 55, 11, 190}), copy(rb, ra, true)};
        auto      *golden     = frame(commands, 3);
        pump(golden);
        auto expected_a = pixels(ra), expected_b = pixels(rb);
        g2d_fence_release(golden);
        for (auto &command : commands)
        {
            command.dst = command.dst == ra ? a : b;
            if (command.src == ra) command.src = a;
        }
        FakeDevice device;
        device.fail_download_at = fault == 0 ? 2 : 0; // First surface readback succeeds, second is partial.
        device.hang             = fault == 1;
        device.mutate_early     = fault == 1;
        device.fail_quiesce     = fault == 1;
        device.reject           = fault == 2;
        device.reject_legacy    = fault == 3;
        device.install_native();
        auto *fence = frame(commands, 3);
        if (fault == 4)
        {
            assert(g2d_fence_cancel(fence) == G2D_OK);
            pump(fence, G2D_CANCELLED);
            assert(!device.native_submits && !info(fence).completed_commands);
        }
        else
        {
            g2d_service();
            if (fault == 1)
            {
                clock_ns += G2D_DEVICE_TIMEOUT_NS;
                g2d_service();
                g2d_service();
                assert(info(fence).state == G2D_FENCE_QUIESCING && device.active && device.live == 2);
                assert(g2d_trim_device_cache() == G2D_BUSY);
                device.fail_quiesce  = false;
                clock_ns            += 10000000;
            }
            pump(fence);
            assert(pixels(a) == expected_a && pixels(b) == expected_b);
            assert(info(fence).cpu_commands == 3 && !info(fence).device_commands);
        }
        g2d_fence_release(fence);
        device.remove();
        g2d_surface_release(a);
        g2d_surface_release(b);
        g2d_surface_release(ra);
        g2d_surface_release(rb);
    }
}

void test_native_frame_allocation_and_cache_limit()
{
    auto *target  = surface();
    auto  command = fill(target);
    for (int failure = 0; failure < 4; ++failure)
    {
        unsigned allocations = live_allocations;
        fail_after           = failure;
        G2DFence *output{};
        assert(g2d_submit_frame(&command, 1, nullptr, 0, &output) == G2D_NO_MEMORY && !output);
        fail_after = -1;
        assert(live_allocations == allocations);
    }
    FakeDevice device;
    device.install_native();
    std::vector<G2DSurface *> clients;
    for (unsigned i = 0; i < G2D_DEVICE_CACHE_SURFACES + 3; ++i)
    {
        auto *entry        = surface(G2D_RGBA8888, 2, 2);
        auto  fill_command = fill(entry);
        auto *fence        = frame(&fill_command, 1);
        pump(fence);
        g2d_fence_release(fence);
        clients.push_back(entry); // Keep live clients to exercise LRU rather than orphan reclamation.
        assert(device.live <= G2D_DEVICE_CACHE_SURFACES);
    }
    G2DDeviceStats stats{};
    assert(g2d_device_stats(&stats) == G2D_OK && stats.resident_surfaces == G2D_DEVICE_CACHE_SURFACES);
    device.remove();
    assert(g2d_device_stats(&stats) == G2D_OK && !stats.resident_surfaces && !stats.resident_bytes);
    for (auto *entry : clients)
        g2d_surface_release(entry);
    g2d_surface_release(target);
}

void test_orphaned_cache_reclamation()
{
    FakeDevice device;
    device.install_native();
    auto *target  = surface();
    auto  command = fill(target);
    auto *fence   = frame(&command, 1);
    pump(fence);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_OK);
    g2d_surface_release(target);
    assert(g2d_service() == G2D_OK && device.live == 1); // Completed fence still owns the Surface.
    g2d_fence_release(fence);
    assert(g2d_service() == G2D_OK && device.live == 1); // CPU map is also an independent owner.
    worker_context = false;
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK && device.live == 1);
    assert(g2d_service() == G2D_BUSY && device.live == 1); // Client release never executes GPU callbacks.
    worker_context = true;
    assert(g2d_service() == G2D_OK && !device.live);
    G2DDeviceStats stats{};
    assert(g2d_device_stats(&stats) == G2D_OK && !stats.resident_surfaces && !stats.resident_bytes);
    device.remove();
}

void test_context_abi_and_startup()
{
    unsigned allocations = live_allocations;
    task_context         = false;
    G2DFence *output     = (G2DFence *)1;
    assert(g2d_runtime_start() == G2D_BAD_CONTEXT);
    assert(g2d_submit(nullptr, 0, nullptr, 0, &output) == G2D_BAD_CONTEXT && !output);
    assert(g2d_register_driver(nullptr, nullptr, nullptr) == G2D_BAD_CONTEXT);
    assert(g2d_service() == G2D_BAD_CONTEXT);
    assert(live_allocations == allocations && !worker_starts);
    task_context = true;
    fail_worker  = true;
    assert(g2d_runtime_start() == G2D_NO_MEMORY);
    fail_worker = false;
    assert(g2d_runtime_start() == G2D_OK && worker_starts == 2);
    assert(g2d_runtime_start() == G2D_OK && worker_starts == 2);
    FakeDevice    device;
    auto          ops = device.ops();
    G2DDriverDesc desc{1, sizeof(G2DDriverDesc), "old", G2D_CAP_FILL};
    assert(g2d_register_driver(&desc, &ops, &device) == G2D_UNSUPPORTED);
    desc.abi_version = G2D_DRIVER_ABI_VERSION;
    ops.struct_size  = 1;
    assert(g2d_register_driver(&desc, &ops, &device) == G2D_INVALID);
    ops          = device.ops();
    ops.download = nullptr;
    assert(g2d_register_driver(&desc, &ops, &device) == G2D_INVALID);
    assert(!device.queries);
}

void test_cpu_ownership_dependencies_and_map()
{
    G2DSurface *source = surface(), *target = surface();
    G2DCommand  first  = fill(source, {103, 47, 80, 127});
    G2DFence   *a      = submit(&first);
    G2DCommand  second = copy(target, source);
    G2DFence   *b      = submit(&second, 1, a);
    first.color        = {};
    second.rect        = {}; // Commands are immutable queue-owned copies.
    g2d_surface_release(source);
    g2d_fence_release(a); // Dependencies and resources stay alive without their caller refs.
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_BUSY);
    assert(g2d_cpu_wait_begin(target, G2D_ACCESS_WRITE, &map, 0) == G2D_BUSY);
    assert(g2d_fence_wait(b, 0) == G2D_PENDING);
    assert(g2d_cpu_wait_begin(target, G2D_ACCESS_READ, &map, 100000000) == G2D_OK);
    assert(g2d_fence_poll(b) == G2D_OK && map.content_version == 2);
    assert(((uint8_t *)map.view.pixels)[0] == 103);
    assert(((uint8_t *)map.view.pixels)[3] == 127);
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    assert(info(b).completed_commands == 1 && info(b).cpu_commands == 1);
    g2d_fence_release(b);
    g2d_surface_release(target);
}

void test_rejections_and_allocation_failure()
{
    G2DSurface *source = surface(), *target = surface();
    G2DCommand  commands[2] = {fill(target), copy(target, source)};
    G2DFence   *output{};
    auto        before = pixels(target);
    commands[1].mode   = 999;
    assert(g2d_submit(commands, 2, nullptr, 0, &output) == G2D_UNSUPPORTED && !output);
    assert(pixels(target) == before);
    commands[1].mode = G2D_COPY_RGBA;
    for (int failure = 0; failure < 3; ++failure)
    {
        unsigned allocations = live_allocations;
        fail_after           = failure;
        assert(g2d_submit(commands, 2, nullptr, 0, &output) == G2D_NO_MEMORY && !output);
        fail_after = -1;
        assert(live_allocations == allocations && pixels(target) == before);
    }
    G2DFence *dependency = submit(commands);
    for (int failure = 0; failure < 4; ++failure)
    {
        unsigned allocations = live_allocations;
        fail_after           = failure;
        assert(g2d_submit(commands, 2, &dependency, 1, &output) == G2D_NO_MEMORY && !output);
        fail_after = -1;
        assert(live_allocations == allocations);
    }
    g2d_fence_cancel(dependency);
    pump(dependency, G2D_CANCELLED);
    g2d_fence_release(dependency);
    assert(pixels(target) == before);
    G2DSurfaceMap lease{};
    assert(g2d_cpu_begin(source, G2D_ACCESS_READ, &lease) == G2D_OK);
    assert(g2d_submit(commands, 2, nullptr, 0, &output) == G2D_BUSY && !output);
    assert(pixels(target) == before); // Partial reservation was rolled back.
    assert(g2d_cpu_end(&lease, nullptr) == G2D_OK);
    assert(g2d_submit(commands, 0, nullptr, 0, &output) == G2D_INVALID);
    assert(g2d_submit(commands, G2D_MAX_COMMANDS + 1, nullptr, 0, &output) == G2D_INVALID);
    G2DFence *nil{};
    assert(g2d_submit(commands, 1, &nil, 1, &output) == G2D_INVALID);
    g2d_surface_release(source);
    g2d_surface_release(target);
}

void test_cancellation_backpressure_and_prefix()
{
    G2DSurface *target      = surface();
    G2DCommand  commands[2] = {fill(target, {1, 2, 3, 4}), fill(target, {99, 98, 97, 96})};
    G2DFence   *a           = submit(commands, 2);
    G2DFence   *b           = submit(commands, 1, a);
    g2d_service();
    assert(info(a).completed_commands == 1);
    assert(g2d_fence_cancel(a) == G2D_OK);
    pump(a, G2D_CANCELLED);
    pump(b, G2D_DEPENDENCY_FAILED);
    assert(pixels(target)[0] == 1 && g2d_surface_content_version(target) == 2);
    g2d_fence_release(a);
    g2d_fence_release(b);
    std::vector<G2DFence *> fences;
    for (unsigned i = 0; i < G2D_MAX_QUEUED_BATCHES; ++i)
        fences.push_back(submit(commands));
    G2DFence *output{};
    assert(g2d_submit(commands, 1, nullptr, 0, &output) == G2D_BUSY && !output);
    for (auto *fence : fences)
    {
        assert(g2d_fence_cancel(fence) == G2D_OK);
        pump(fence, G2D_CANCELLED);
        assert(info(fence).completed_commands == 0);
        g2d_fence_release(fence);
    }
    assert(pixels(target)[0] == 1);
    g2d_surface_release(target);
}

void test_mixed_dispatch_and_cache()
{
    FakeDevice device;
    device.reject_legacy = true;
    device.install();
    // A valid registered backend must never take ownership of legacy stack views.
    uint8_t        borrowed_pixels[16]{};
    G2DSurfaceView borrowed{};
    G2DRect        borrowed_rect{0, 0, 2, 2};
    assert(g2d_view_init_packed(&borrowed, borrowed_pixels, 2, 2, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_fill_rect(&borrowed, &borrowed_rect, {1, 2, 3, 4}) == G2D_OK);
    assert(!device.queries && !device.submits && borrowed_pixels[0] == 1);
    G2DSurface *source = surface(), *target = surface(G2D_BGRA8888), *reference = surface(G2D_BGRA8888);
    G2DCommand  commands[5] = {fill(source, {200, 80, 30, 128}), fill(target), copy(target, source, true),
                               copy(target, source), copy(target, target)};
    commands[3].rect        = {-2, -1, 7, 6};
    commands[3].dst_x       = -1;
    commands[3].dst_y       = 1;
    commands[4].rect        = {0, 0, 6, 4};
    commands[4].dst_x       = 1;
    commands[4].dst_y       = 1; // Same-surface overlapping copy must retain memmove semantics.
    G2DFence *fence         = submit(commands, 5);
    pump(fence);
    assert(info(fence).device_commands == 4 && info(fence).cpu_commands == 1);
    assert(device.submits == 4 && device.uploads == 3 && device.downloads == 4 && !device.live);
    assert(device.reentry_checked);
    auto output = pixels(target);
    g2d_fence_release(fence);
    device.remove();
    for (auto &command : commands)
    {
        if (command.dst == target) command.dst = reference;
        if (command.src == target) command.src = reference;
    }
    fence = submit(commands, 5);
    pump(fence);
    assert(pixels(reference) == output);
    g2d_fence_release(fence);
    g2d_surface_release(source);
    g2d_surface_release(target);
    g2d_surface_release(reference);
}

void test_unsupported_and_preaccept_failures()
{
    for (unsigned fault = 0; fault < 6; ++fault)
    {
        FakeDevice device;
        device.only_rgba   = fault == 0;
        device.fail_create = fault == 1;
        device.fail_upload = fault == 2;
        device.reject      = fault == 3;
        device.install(fault == 4 ? G2D_CAP_BLIT : G2D_CAP_FILL);
        G2DSurface *target  = surface(G2D_BGRA8888);
        G2DCommand  command = fill(target, {22, 44, 66, 88});
        G2DFence   *fence   = submit(&command);
        if (fault == 5) fail_after = 0; // Staging allocation fails after acceptance of the managed batch.
        g2d_service();
        fail_after = -1;
        pump(fence);
        assert(info(fence).cpu_commands == 1 && !info(fence).device_commands);
        assert(pixels(target)[0] == 66 && pixels(target)[3] == 88);
        assert(!device.live && !device.active);
        g2d_fence_release(fence);
        g2d_surface_release(target);
        device.remove();
    }
}

void test_partial_device_failure_and_quarantine()
{
    for (unsigned fault = 0; fault < 4; ++fault)
    {
        G2DSurface *source = surface(), *target = surface(), *reference = surface();
        cpu_fill(source, {210, 160, 50, 128});
        cpu_fill(target, {30, 70, 120, 180});
        cpu_fill(reference, {30, 70, 120, 180});
        G2DCommand command = copy(reference, source, true);
        G2DFence  *golden  = submit(&command);
        pump(golden);
        auto expected = pixels(reference);
        g2d_fence_release(golden);
        FakeDevice device;
        device.mutate_early  = fault != 2;
        device.hang          = fault == 0 || fault == 3;
        device.fail_poll     = fault == 1;
        device.fail_download = fault == 2;
        device.fail_quiesce  = fault == 3;
        device.install();
        command.dst     = target;
        G2DFence *fence = submit(&command);
        g2d_service(); // Dispatch. The private GPU copy may already be partially changed.
        assert(info(fence).state == G2D_FENCE_DEVICE_PENDING);
        assert(g2d_fence_wait(fence, 0) == G2D_PENDING);
        if (device.hang)
        {
            assert(g2d_fence_wait(fence, 1000000) == G2D_TIMED_OUT);
            clock_ns += G2D_DEVICE_TIMEOUT_NS;
        }
        for (unsigned step = 0; step < 4 && info(fence).state != G2D_FENCE_QUIESCING; ++step)
            g2d_service();
        assert(info(fence).state == G2D_FENCE_QUIESCING);
        assert(g2d_unregister_driver(&device) == G2D_BUSY);
        g2d_service();
        if (fault == 3)
        {
            assert(g2d_fence_poll(fence) == G2D_PENDING && device.live == 2 && device.active);
            G2DSurfaceMap map{};
            assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_BUSY);
            assert(g2d_cpu_wait_begin(target, G2D_ACCESS_READ, &map, 1000000) == G2D_TIMED_OUT);
            // Quarantine survives a waiter giving up; retry only reclaims after hardware proves quiescence.
            device.fail_quiesce  = false;
            clock_ns            += 10000000;
        }
        pump(fence);
        assert(pixels(target) == expected); // Non-idempotent blend must be replayed exactly once.
        assert(info(fence).cpu_commands == 1 && info(fence).device_commands == 0);
        assert(info(fence).device_status == (device.hang ? G2D_TIMED_OUT : G2D_DEVICE_LOST));
        assert(!device.active && !device.live);
        g2d_fence_release(fence);
        // A faulted backend stays disabled: further batches use CPU until explicit unregister/register.
        unsigned submitted = device.submits;
        fence              = submit(&command);
        pump(fence);
        assert(device.submits == submitted);
        g2d_fence_release(fence);
        device.remove();
        g2d_surface_release(source);
        g2d_surface_release(target);
        g2d_surface_release(reference);
    }
}

struct ExternalProbe
{
    FakeDevice *device;
    G2DFence *previous;
    unsigned *executed, *released;
};

G2DStatus execute_external_probe(void *opaque)
{
    auto &probe = *static_cast<ExternalProbe *>(opaque);
    assert(g2d_platform_is_worker() && !lock_depth && !probe.device->active);
    if (probe.previous) assert(g2d_fence_poll(probe.previous) == G2D_OK);
    // The same executor excludes driver removal for the entire render call.
    assert(g2d_unregister_driver(probe.device) == G2D_BUSY);
    ++*probe.executed;
    return G2D_OK;
}

void release_external_probe(void *opaque)
{
    auto *probe = static_cast<ExternalProbe *>(opaque);
    assert(!lock_depth);
    ++*probe->released;
    free(probe);
}

void test_external_render_fifo_and_ownership()
{
    FakeDevice device;
    device.install();
    G2DSurface *target = surface();
    G2DCommand command = fill(target, {21, 43, 65, 255});
    G2DFence *previous = submit(&command);
    g2d_service();
    assert(device.active && g2d_fence_poll(previous) == G2D_PENDING);
    unsigned executed = 0, released = 0;
    auto prepare = [&]()
    {
        auto *probe = static_cast<ExternalProbe *>(malloc(sizeof(ExternalProbe)));
        assert(probe);
        *probe = {&device, previous, &executed, &released};
        return probe;
    };
    G2DFence *render = nullptr;
    assert(g2d_submit_external(execute_external_probe, prepare(), release_external_probe, &render) == G2D_OK);
    g2d_fence_release(render); // The worker now exclusively owns callback storage.
    for (unsigned step = 0; step < 12; ++step) g2d_service();
    assert(executed == 1 && released == 1 && g2d_fence_poll(previous) == G2D_OK);

    assert(g2d_submit_external(execute_external_probe, prepare(), release_external_probe, &render) == G2D_OK);
    assert(g2d_fence_cancel(render) == G2D_OK);
    pump(render, G2D_CANCELLED);
    assert(executed == 1 && released == 1); // Caller still retains completion storage.
    g2d_fence_release(render);
    assert(released == 2);

    ExternalProbe *rejected = prepare();
    fail_after = 0;
    assert(g2d_submit_external(execute_external_probe, rejected, release_external_probe, &render) == G2D_NO_MEMORY);
    fail_after = -1;
    assert(!render && released == 2); // A rejected submit never consumes the context.
    release_external_probe(rejected);
    for (unsigned index = 0; index < G2D_MAX_QUEUED_BATCHES; ++index)
    {
        assert(g2d_submit_external(execute_external_probe, prepare(), release_external_probe, &render) == G2D_OK);
        g2d_fence_release(render);
    }
    rejected = prepare();
    assert(g2d_submit_external(execute_external_probe, rejected, release_external_probe, &render) == G2D_BUSY);
    release_external_probe(rejected);
    for (unsigned index = 0; index < G2D_MAX_QUEUED_BATCHES; ++index) g2d_service();
    assert(executed == 1 + G2D_MAX_QUEUED_BATCHES && released == 4 + G2D_MAX_QUEUED_BATCHES);
    g2d_fence_release(previous);
    G2DFence *following = submit(&command);
    pump(following);
    assert(info(following).device_commands == 1);
    g2d_fence_release(following);
    g2d_surface_release(target);
    device.remove();
}

void test_cancel_inflight_and_driver_lifetime()
{
    FakeDevice device;
    device.install();
    G2DSurface *target      = surface();
    G2DCommand  commands[2] = {fill(target, {3, 5, 7, 9}), fill(target, {10, 20, 30, 40})};
    G2DFence   *fence       = submit(commands, 2);
    g2d_service();
    uint64_t generation = device.ticket.device_generation;
    assert(g2d_unregister_driver(&device) == G2D_BUSY);
    assert(g2d_fence_cancel(fence) == G2D_OK);
    pump(fence, G2D_CANCELLED);
    assert(info(fence).completed_commands == 1 && info(fence).device_commands == 1);
    assert(pixels(target)[0] == 3);
    g2d_fence_release(fence);
    device.remove();
    device.install();
    fence = submit(commands);
    g2d_service();
    assert(device.ticket.device_generation > generation && device.ticket.sequence == 1);
    g2d_fence_release(fence); // Drop the final caller reference while the device is still using the resources.
    g2d_surface_release(target);
    for (unsigned i = 0; i < 5; ++i)
        g2d_service();
    device.remove();
}

void test_cancel_timedout_work()
{
    FakeDevice device;
    device.hang = device.mutate_early = true;
    device.install();
    G2DSurface *target  = surface();
    auto        before  = pixels(target);
    G2DCommand  command = fill(target);
    G2DFence   *fence   = submit(&command);
    g2d_service();
    g2d_fence_cancel(fence);
    clock_ns += G2D_DEVICE_TIMEOUT_NS;
    pump(fence, G2D_CANCELLED);
    assert(info(fence).completed_commands == 0 && pixels(target) == before);
    g2d_fence_release(fence);
    g2d_surface_release(target);
    device.remove();
}

void test_device_blend_and_clipping_matrix()
{
    const uint8_t alphas[] = {0, 1, 10, 11, 127, 128, 254, 255};
    for (uint32_t format : {G2D_RGBA8888, G2D_BGRA8888})
    {
        G2DSurface   *source = surface(format, 13, 9), *target = surface(format, 11, 8);
        G2DSurface   *reference = surface(format, 11, 8);
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(source, G2D_ACCESS_WRITE, &map) == G2D_OK);
        for (unsigned y = 0; y < 9; ++y)
            for (unsigned x = 0; x < 13; ++x)
            {
                uint8_t *pixel = (uint8_t *)map.view.pixels + y * map.view.desc.stride_bytes + x * 4;
                pixel[0]       = (uint8_t)(x * 19 + y);
                pixel[1]       = (uint8_t)(x + y * 23);
                pixel[2]       = (uint8_t)(199 - x * 7);
                pixel[3]       = alphas[x % 8];
            }
        assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
        std::vector<G2DCommand> commands;
        commands.push_back(fill(reference, {77, 49, 103, 180}));
        for (unsigned mode = 0; mode <= G2D_BLEND_LEGACY_PEEK; ++mode)
        {
            G2DCommand command = copy(reference, source, true);
            command.mode       = mode;
            command.rect       = {-2, -1, 13, 10};
            command.dst_x      = -1 + (int)mode;
            command.dst_y      = 1 - (int)mode;
            commands.push_back(command);
        }
        for (unsigned mode = 0; mode <= G2D_COPY_RGB_ZERO_ALPHA; ++mode)
        {
            G2DCommand command      = copy(reference, source);
            command.mode            = mode;
            command.alpha_threshold = 10;
            command.rect            = {1, 2, 6, 5};
            command.dst_x           = 3;
            command.dst_y           = 2;
            commands.push_back(command);
        }
        G2DCommand empty = fill(reference);
        empty.rect       = {-2147483647, 0, 2, 4};
        commands.push_back(empty);
        G2DFence *golden = submit(commands.data(), (unsigned)commands.size());
        pump(golden);
        auto expected = pixels(reference);
        g2d_fence_release(golden);
        for (auto &command : commands)
            command.dst = target;
        FakeDevice device;
        device.install();
        G2DFence *fence = submit(commands.data(), (unsigned)commands.size());
        pump(fence);
        assert(pixels(target) == expected);
        assert(info(fence).device_commands == 8 && info(fence).cpu_commands == 1);
        assert(g2d_surface_content_version(target) == 9);
        g2d_fence_release(fence);
        device.remove();
        g2d_surface_release(source);
        g2d_surface_release(target);
        g2d_surface_release(reference);
    }
}

void test_recovery_preserves_completed_device_prefix()
{
    G2DSurface *source = surface(), *target = surface(), *reference = surface();
    cpu_fill(source, {200, 80, 30, 128});
    cpu_fill(target, {50, 70, 90, 170});
    cpu_fill(reference, {50, 70, 90, 170});
    G2DCommand commands[3] = {copy(reference, source, true), copy(reference, source, true),
                              copy(reference, source, true)};
    G2DFence  *golden      = submit(commands, 3);
    pump(golden);
    auto expected = pixels(reference);
    g2d_fence_release(golden);
    for (auto &command : commands)
        command.dst = target;
    FakeDevice device;
    device.install();
    G2DFence *fence = submit(commands, 3);
    for (unsigned i = 0; i < 10 && !info(fence).completed_commands; ++i)
        g2d_service();
    assert(info(fence).device_commands == 1);
    device.hang = device.mutate_early = true;
    g2d_service();
    clock_ns += G2D_DEVICE_TIMEOUT_NS;
    pump(fence);
    assert(info(fence).device_commands == 1 && info(fence).cpu_commands == 2);
    assert(g2d_surface_content_version(target) == 5 && pixels(target) == expected);
    g2d_fence_release(fence);
    device.remove();
    g2d_surface_release(source);
    g2d_surface_release(target);
    g2d_surface_release(reference);
}

void test_concurrent_publication_and_mapping()
{
    std::atomic<bool>        done{false};
    std::thread              worker([&] {
        while (!done)
        {
            g2d_service();
            std::this_thread::yield();
        }
    });
    std::vector<std::thread> producers;
    for (unsigned index = 0; index < 4; ++index)
        producers.emplace_back([index] {
            G2DSurface *target = surface();
            for (unsigned round = 0; round < 100; ++round)
            {
                G2DCommand command = fill(target, {(uint8_t)(round + index), 22, 33, 255});
                G2DFence  *fence{};
                for (;;)
                {
                    G2DStatus status = g2d_submit(&command, 1, nullptr, 0, &fence);
                    if (status == G2D_OK) break;
                    assert(status == G2D_BUSY);
                    std::this_thread::yield();
                }
                while (g2d_fence_poll(fence) == G2D_PENDING)
                    std::this_thread::yield();
                assert(g2d_fence_poll(fence) == G2D_OK);
                assert(pixels(target)[0] == (uint8_t)(round + index));
                g2d_fence_release(fence);
            }
            g2d_surface_release(target);
        });
    for (auto &producer : producers)
        producer.join();
    done = true;
    worker.join();
}
} // namespace

int main()
{
    test_context_abi_and_startup();
    test_cpu_ownership_dependencies_and_map();
    test_rejections_and_allocation_failure();
    test_cancellation_backpressure_and_prefix();
    test_mixed_dispatch_and_cache();
    test_unsupported_and_preaccept_failures();
    test_partial_device_failure_and_quarantine();
    test_cancel_inflight_and_driver_lifetime();
    test_external_render_fifo_and_ownership();
    test_cancel_timedout_work();
    test_device_blend_and_clipping_matrix();
    test_recovery_preserves_completed_device_prefix();
    test_native_frame_residency_and_cpu_invalidation();
    test_native_frame_recovery_and_cancellation();
    test_native_frame_allocation_and_cache_limit();
    test_orphaned_cache_reclamation();
    test_joint_driver_and_display_registration();
    test_display_residency_ownership_and_quarantine();
    test_legacy_callback_table_sizes();
    test_region_upload_and_display_damage();
    test_resident_sparse_upload();
    test_display_damage_switches_source();
    test_display_admission_during_external_render();
    test_queued_display_order_lifetime_and_worker();
    test_queued_display_cancel_dependency_replacement_and_allocations();
    test_queued_display_fault_keeps_reservation_until_quiesce();
    test_native_preparation_fault_quiesces_before_cpu_replay();
    test_concurrent_publication_and_mapping();
    G2DQueueStats stats{};
    assert(g2d_queue_stats(&stats) == G2D_OK);
    assert(!stats.queued_batches && stats.submitted == stats.completed && stats.device_timeouts == 5);
    assert(stats.quiesce_failures && stats.device_commands && stats.cpu_commands && stats.fallbacks);
    assert(live_allocations == 0);
    std::puts(
        "2D queue: ownership, dependencies, mixed dispatch, timeout, quarantine, cancellation and concurrency passed");
    return 0;
}
