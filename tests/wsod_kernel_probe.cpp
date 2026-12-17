// SPDX-License-Identifier: Apache-2.0
// Linked only into disposable test kernels via --wrap; no production trigger.
#include <cpu/lock.h>
#include <fs/vfs/vfs.h>
#include <ioctl.h>
#include <proto.hpp>
#include <task/scheduler.h>
#include <wsod.h>
#include <wsod_product.h>
#include <wsod_storage.h>
extern spin_t serial_lock, page_lock;

extern "C" bool          __real__Z16xj380_wsod_startv();
static volatile uint64_t heartbeats[4];
static void              heartbeat(void *arg)
{
    unsigned i = (uint64_t)arg;
    for (;;)
    {
        ++heartbeats[i];
        scheduler_sleep_ns(1000000);
    }
}

static void trigger(void *)
{
    for (unsigned i = 0; i < 4; ++i)
        create_kernel_thread((void *)heartbeat, (void *)(uint64_t)i, (char *)"WSOD_HEARTBEAT", nullptr);
    uint64_t start = nanoTime();
    while (!xj380_wsod_ready() && nanoTime() - start < 120000000000ULL)
        scheduler_sleep_ns(10000000);
    if (!xj380_wsod_ready())
    {
        write_serial_string("WSOD_PROBE FAIL storage not armed\n");
        return;
    }
    vfs_node_t pending = vfs_open("/system/wsod/.pending");
    char       byte    = 'X';
    if (!pending || vfs_write(pending, &byte, 0, 1) == 1 || vfs_resize(pending, 0) == 0 ||
        vfs_rename(pending, "/system/wsod/stolen") == 0)
    {
        write_serial_string("WSOD_PROBE FAIL pending mutable\n");
        return;
    }
    vfs_close(pending);
    scheduler_sleep_ns(1000000000ULL);
    write_serial_fmt("WSOD_PROBE SENTINEL heartbeats=%llu,%llu,%llu,%llu\n", heartbeats[0], heartbeats[1],
                     heartbeats[2], heartbeats[3]);
#if WSOD_PROBE == 5
    spin_lock(&serial_lock);
    spin_lock(&page_lock);
    no_regs_wsod("QEMU_LOCKED");
#elif WSOD_PROBE == 1
    no_regs_wsod("QEMU_NO_REGS");
#elif WSOD_PROBE == 2
    *(volatile uint64_t *)0x12345000 = 0xface;
#elif WSOD_PROBE == 3
    // A bad stack makes exception delivery itself fail. #DF must use its IST.
    asm volatile("xor %%rsp, %%rsp; ud2" : : : "memory");
#else
    asm volatile("mov $0x1122334455667788, %%rax; mov $0x123456789abcdef0, %%r15; ud2" : : : "rax", "r15", "memory");
#endif
}
extern "C" bool __wrap__Z16xj380_wsod_startv()
{
#if WSOD_PROBE == 4
    no_regs_wsod("QEMU_EARLY");
#endif
    bool result = __real__Z16xj380_wsod_startv();
    create_kernel_thread((void *)trigger, nullptr, (char *)"WSOD_PROBE", nullptr);
    return result;
}
