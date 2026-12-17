#include <device.h>
#include <errno.h>
#include <graphics/accel2d_display.h>
#include <graphics/diagnostic_log.h>
#include <graphics/gpu_platform.h>
#include <graphics/perf.h>
#include <task/pcb.h>

namespace {
size_t read_stats(int, uint8_t *buffer, size_t bytes, size_t)
{
    // devfs stream reads recognize only -1 as failure before their bounce
    // copy. Other negative errno values would be mistaken for a byte count.
    if (bytes < sizeof(GraphicsPerfSnapshot)) return size_t(VFS_STATUS_FAILED);
    GraphicsPerfSnapshot snapshot{};
    graphics_perf_snapshot(&snapshot);
    // User copies may fault; never keep the statistics lock across this copy.
    memcpy(buffer, &snapshot, sizeof(snapshot));
    return sizeof(snapshot);
}

size_t control(int, uint8_t *buffer, size_t bytes, size_t)
{
    // Copy once before validation. No borrowed user address survives this call.
    char command[6]{};
    if (bytes != 5 && bytes != 6) return size_t(-EINVAL);
    memcpy(command, buffer, bytes);
    if (bytes == 6 && !memcmp(command, "start\n", 6))
    {
        const auto *task = get_current_task();
        const uint64_t pid = task && task->parent_group ? uint64_t(task->parent_group->pid) : 0;
        return graphics_perf_start(g2d_driver_capabilities(), pid) ? bytes : size_t(-EBUSY);
    }
    if (bytes == 5 && !memcmp(command, "stop\n", 5))
    {
        GraphicsPerfPaintSnapshot paint{};
        if (!graphics_perf_stop(g2d_driver_capabilities(), &paint)) return size_t(-EINVAL);
        graphics_diagnostics_printf(
            "GFXPERF PAINT session=%llu pid=%llu native_batches=%llu seeded=%llu partial=%llu cpu_published=%llu "
            "fills=%llu blits=%llu composites=%llu device=%llu composed_presents=%llu\n",
            (unsigned long long)paint.session, (unsigned long long)paint.owner_pid,
            (unsigned long long)paint.native_batches, (unsigned long long)paint.seeded_batches,
            (unsigned long long)paint.partial_batches, (unsigned long long)paint.cpu_publications,
            (unsigned long long)paint.fills, (unsigned long long)paint.blits, (unsigned long long)paint.composites,
            (unsigned long long)paint.device_commands, (unsigned long long)paint.composed_presents);
        return bytes;
    }
    return size_t(-EINVAL);
}
} // namespace

void graphics_perf_initialize(uint32_t width, uint32_t height)
{
    GpuPciDevice pci{};
    gpu_pci_device(0, &pci);
    graphics_perf_output(width, height, pci.vendor, pci.device, g2d_driver_capabilities());
    device_t device{};
    device.read  = read_stats;
    device.write = control;
    device.flag  = 1;
    device.size = device.max_size = sizeof(GraphicsPerfSnapshot);
    device.sector_size            = 1;
    device.type                   = DEVICE_STREAM;
    strcpy(device.drive_name, "gfxperf");
    regist_device(nullptr, device);
}

void graphics_perf_service()
{
    // Recover from a killed/abandoned diagnostic app. This is checked once per
    // second by the worker, never from an IRQ or a sheet metadata lock.
    static uint64_t next_check;
    if (!graphics_perf_enabled()) return;
    const uint64_t now = gpu_now_ns();
    if (now < next_check) return;
    next_check = now + 1000000000ULL;
    graphics_perf_expire(now);
}
