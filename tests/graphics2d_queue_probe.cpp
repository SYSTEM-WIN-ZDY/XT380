// Optional QEMU-only module. Not part of the production image or the default build.
// It uses private software device storage to exercise the real worker/driver protocol, not GPU performance.
#include <graphics/accel2d_driver.h>
#include <krlibc.h>
#include <proto.hpp>
#include <task/kernel_worker.h>
#include <task/scheduler.h>

namespace {
struct DeviceSurface
{
    G2DSurfaceView view;
};

struct TestDevice
{
    G2DDriverOperation operation;
    G2DDriverFence     ticket;
    unsigned           live, polls;
    bool               active, hang;
} device;

bool check(bool passed, const char *step)
{
    if (!passed) write_serial_fmt("G2D_QUEUE_FAIL %s\n", step);
    return passed;
}

G2DStatus query(void *, const G2DCommand *command)
{
    return command->type == G2D_OP_FILL ? G2D_OK : G2D_UNSUPPORTED;
}

G2DStatus create(void *, const G2DSurfaceDesc *desc, void **object)
{
    *object      = nullptr;
    auto *result = (DeviceSurface *)malloc(sizeof(DeviceSurface));
    if (!result) return G2D_NO_MEMORY;
    void *pixels = malloc(desc->stride_bytes * desc->height);
    if (!pixels)
    {
        free(result);
        return G2D_NO_MEMORY;
    }
    result->view = {*desc, pixels, desc->stride_bytes * desc->height, G2D_ACCESS_READ_WRITE};
    ++device.live;
    *object = result;
    return G2D_OK;
}

void release(void *, void *object)
{
    auto *surface = (DeviceSurface *)object;
    free(surface->view.pixels);
    free(surface);
    --device.live;
}

G2DStatus upload(void *, void *object, const G2DSurfaceView *host)
{
    memcpy(((DeviceSurface *)object)->view.pixels, host->pixels, host->bytes);
    return G2D_OK;
}

G2DStatus download(void *, void *object, const G2DRect *rect, G2DSurfaceView *staging)
{
    return g2d_blit(staging, 0, 0, &((DeviceSurface *)object)->view, rect, G2D_COPY_RGBA, 0);
}

G2DStatus submit(void *, const G2DDriverOperation *operation, G2DDriverFence ticket)
{
    if (device.active) return G2D_BUSY;
    device.operation = *operation;
    device.ticket    = ticket;
    device.polls     = 0;
    device.active    = true;
    // Change private device bytes immediately: timeout replay must still use untouched CPU pixels.
    G2DOperation op = {operation->type,  operation->mode,  &((DeviceSurface *)operation->dst)->view,
                       nullptr,          operation->rect,  operation->dst_x,
                       operation->dst_y, operation->color, operation->alpha_threshold};
    g2d_execute(&op);
    return G2D_PENDING;
}

G2DStatus poll(void *, G2DDriverFence ticket)
{
    if (ticket.device_generation != device.ticket.device_generation || ticket.sequence != device.ticket.sequence)
        return G2D_DEVICE_LOST;
    if (device.hang || ++device.polls < 2) return G2D_PENDING;
    device.active = false;
    return G2D_OK;
}

G2DStatus quiesce(void *)
{
    device.active = false;
    return G2D_OK;
}

G2DCommand fill(G2DSurface *surface, G2DColor color)
{
    G2DCommand result  = {};
    result.struct_size = sizeof(result);
    result.type        = G2D_OP_FILL;
    result.dst         = surface;
    result.rect        = {0, 0, 64, 48};
    result.color       = color;
    return result;
}

G2DStatus wait_worker(G2DFence *fence)
{
    uint64_t started = nanoTime();
    while (g2d_fence_poll(fence) == G2D_PENDING && nanoTime() - started < 10000000000ULL)
        scheduler_sleep_ns(1000000ULL);
    return g2d_fence_poll(fence); // Never call service/wait: only the permanent core worker can execute these jobs.
}

void worker(void *)
{
    G2DDriverDesc desc = {G2D_DRIVER_ABI_VERSION, sizeof(desc), "qemu-protocol-test", G2D_CAP_FILL};
    G2DDriverOps  ops  = {
        G2D_DRIVER_ABI_VERSION, sizeof(ops), query, create, release, upload, download, submit, poll, quiesce};
    if (!check(g2d_register_driver(&desc, &ops, &device) == G2D_OK, "register")) return;
    G2DSurfaceDesc layout = {64, 48, 64 * 4 + 16, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    G2DSurface    *source = nullptr, *target = nullptr;
    if (!check(g2d_surface_create(&layout, &source) == G2D_OK && g2d_surface_create(&layout, &target) == G2D_OK,
               "create"))
        return;
    G2DCommand commands[3] = {fill(source, {200, 70, 30, 128}), fill(target, {20, 40, 80, 190}), {}};
    commands[2]            = commands[1];
    commands[2].type       = G2D_OP_COMPOSITE;
    commands[2].mode       = G2D_BLEND_LEGACY_COVERAGE;
    commands[2].src        = source;
    G2DFence *fence        = nullptr;
    if (!check(g2d_submit(commands, 3, nullptr, 0, &fence) == G2D_OK, "submit")) return;
    g2d_surface_release(source);
    if (!check(wait_worker(fence) == G2D_OK, "worker-completion")) return;
    G2DFenceInfo info = {};
    g2d_fence_info(fence, &info);
    if (!check(info.device_commands == 2 && info.cpu_commands == 1, "mixed-backends")) return;
    G2DColor      expected = g2d_blend_coverage({200, 70, 30, 128}, {20, 40, 80, 190}, 128);
    G2DSurfaceMap map      = {};
    if (!check(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_OK, "map")) return;
    bool equal = true;
    for (unsigned y = 0; y < 48; ++y)
        for (unsigned x = 0; x < 64; ++x)
        {
            const uint8_t *pixel = (const uint8_t *)map.view.pixels + y * map.view.desc.stride_bytes + x * 4;
            equal                = equal && !memcmp(pixel, &expected, 4);
        }
    g2d_cpu_end(&map, nullptr);
    if (!check(equal, "mixed-pixels")) return;
    g2d_fence_release(fence);
    write_serial_string("G2D_QUEUE_CHECK {\"mixed\":true,\"pixels\":3072,\"device_commands\":2,\"cpu_commands\":1}\n");

    device.hang        = true;
    G2DCommand timeout = fill(target, {11, 22, 33, 44});
    if (!check(g2d_submit(&timeout, 1, nullptr, 0, &fence) == G2D_OK, "timeout-submit")) return;
    if (!check(wait_worker(fence) == G2D_OK, "timeout-recovery")) return;
    g2d_fence_info(fence, &info);
    if (!check(info.device_status == G2D_TIMED_OUT && info.cpu_commands == 1, "timeout-info")) return;
    if (!check(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_OK, "timeout-map")) return;
    equal = !memcmp(map.view.pixels, &timeout.color, 4);
    g2d_cpu_end(&map, nullptr);
    if (!check(equal, "timeout-pixels")) return;
    g2d_fence_release(fence);
    g2d_surface_release(target);
    G2DStatus removed;
    do
    {
        removed = g2d_unregister_driver(&device);
        if (removed == G2D_BUSY) scheduler_sleep_ns(1000000ULL);
    } while (removed == G2D_BUSY);
    if (!check(removed == G2D_OK && !device.live && !device.active, "retirement")) return;
    write_serial_string("G2D_QUEUE_CHECK {\"timeout_replay\":true,\"private_storage_retired\":true}\n");
    write_serial_string("G2D_QUEUE_PASS\n");
}
} // namespace

extern "C" __attribute__((used, visibility("default"))) int dlmain()
{
    // Loading can precede scheduler startup. Only publish a worker here; all rendering/waits run later.
    __SIZE_TYPE__ tid = create_kernel_worker((void *)worker, nullptr, "g2d-test");
    return (int64_t)tid < 0 ? -1 : 0;
}
