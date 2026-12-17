// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <atomic>
#include <thread>
#include <new>
#include <block_access.h>

enum TaskStatus { RUNNING, WAIT, DEATH, OUT };
struct Task
{
    uint64_t tid;
    TaskStatus status = RUNNING;
    bool current_ref = false, selected_ref = false, retired_ref = false;
    bool *parent_live = nullptr;
} first{1}, second{2};
using tcb_t = Task *;
static thread_local tcb_t current = &first;
tcb_t get_current_task() { return current; }
bool scheduler_task_referenced(tcb_t task)
{
    return task->current_ref || task->selected_ref || task->retired_ref;
}
static thread_local unsigned host_lock_depth;
#include "block_access_host.inc"

static BlockExtent extent(unsigned id)
{
    BlockExtent result;
    assert(block_access_resolve(id, 0, &result) == 0);
    return result;
}

static void whole(unsigned id, uint64_t bytes = 1024 * 1024, bool flush_supported = true)
{
    assert(block_access_register_whole(id, bytes, flush_supported) == 0);
    assert(block_access_publish_device(id, block_access_generation(id)) == 0);
}

static void slice(unsigned id, unsigned parent, uint64_t offset, uint64_t bytes)
{
    assert(block_access_register_slice(id, parent, offset, bytes) == 0);
    assert(block_access_publish_device(id, block_access_generation(id)) == 0);
}

static void ranges()
{
    whole(0); slice(1, 0, 4096, 65536); slice(2, 0, 131072, 65536); slice(3, 0, 4096, 65536);
    BlockAccessToken mounted, token, io;
    assert(block_access_claim(extent(1), false, &mounted) == 0);
    assert(block_access_claim(extent(3), false, &token) == -EBUSY);
    assert(block_access_claim(extent(0), true, &token) == -EBUSY);
    assert(block_access_claim(extent(2), true, &token) == 0);
    current = &second;
    assert(block_access_io_begin(1, 0, 0, 512, &io) == 0); block_access_io_end(io);
    assert(block_access_io_begin(2, 0, 0, 512, &io) == -EBUSY);
    assert(block_access_release(token) == -EPERM);
    assert(block_access_scan_begin(0, &io) == -EBUSY);
    assert(block_access_unregister(0) == -EBUSY);
    current = &first;
    assert(block_access_io_begin(0, 0, 131072, 512, &io) == 0); block_access_io_end(io);
    assert(block_access_io_begin(0, 0, 130560, 1024, &io) == -EBUSY);
    assert(block_access_flush_begin(0, 0, &io) == -EBUSY);
    assert(block_access_flush_begin(2, 0, &io) == 0); block_access_io_end(io);
    assert(block_access_release(token) == 0);
    assert(block_access_release(mounted) == 0);
    assert(block_access_io_begin(1, 0, 0, 4096, &io) == 0);
    assert(block_access_claim(extent(3), true, &token) == -EBUSY);
    block_access_io_end(io);
    assert(block_access_claim(extent(3), true, &token) == 0);
    block_access_poison(token);
    assert(block_access_release(token) == -EIO);
    assert(block_access_io_begin(1, 0, 0, 512, &io) == -EIO);
    assert(block_access_io_begin(2, 0, 0, 512, &io) == 0); block_access_io_end(io);
}

static void generation()
{
    assert(block_access_register_whole(0, 65536) == 0);
    uint64_t old = block_access_generation(0);
    BlockExtent ignored;
    assert(block_access_resolve(0, old, &ignored) == -ENODEV); // Staged is not usable.
    assert(block_access_publish_device(0, old + 1) == -ENODEV);
    assert(block_access_publish_device(0, old) == 0);
    slice(1, 0, 4096, 4096);
    BlockExtent stale = extent(1);
    assert(block_access_unregister(0) == 0);
    whole(0, 65536);
    assert(block_access_publish_device(0, old) == -ENODEV);
    assert(block_access_resolve(0, old, &ignored) == -ENODEV);
    assert(block_access_resolve(1, stale.generation, &ignored) == -ENODEV);
    BlockAccessToken token;
    assert(block_access_claim(stale, true, &token) == -ENODEV);
    slice(1, 0, 4096, 4096);
    assert(extent(1).physical_generation != stale.physical_generation);
    BlockExtent forged = extent(1); forged.start--;
    assert(block_access_claim(forged, true, &token) == -ENODEV);
    assert(block_access_register_slice(2, 0, UINT64_MAX, 512) == -EINVAL);
    assert(block_access_register_slice(2, 0, 65024, 1024) == -EINVAL);
}

static void tickets_case()
{
    whole(0);
    BlockAccessToken all[128], token;
    for (auto &ticket : all) assert(block_access_io_begin(0, 0, 0, 512, &ticket) == 0);
    assert(block_access_io_begin(0, 0, 0, 512, &token) == -ENOSPC);
    assert(block_access_claim(extent(0), true, &token) == -EBUSY);
    for (auto ticket : all) block_access_io_end(ticket);
    assert(block_access_claim(extent(0), true, &token) == 0);
    block_access_io_end(all[0]); // A retired token cannot end a newer lifetime.
    current = &second;
    assert(block_access_io_begin(0, 0, 0, 512, &all[0]) == -EBUSY);
    current = &first;
    assert(block_access_release(token) == 0);
    BlockAccessToken leases[64];
    for (unsigned i = 0; i < 64; ++i)
    {
        slice(i + 1, 0, i * 1024, 512);
        assert(block_access_claim(extent(i + 1), false, &leases[i]) == 0);
    }
    slice(65, 0, 65536, 512);
    assert(block_access_claim(extent(65), false, &token) == -ENOSPC);
    for (auto lease : leases) assert(block_access_release(lease) == 0);
}

static void abandon(bool live_io)
{
    whole(0); whole(1);
    BlockAccessToken lease, io, token;
    assert(block_access_claim(extent(0), true, &lease) == 0);
    if (live_io) assert(block_access_io_begin(0, 0, 0, 512, &io) == 0);
    uint64_t tid = first.tid;
    block_access_abandon_owner(&first, tid);
    first.tid = 100; // The same TCB address now denotes another task.
    if (live_io) block_access_io_end(io);
    assert(block_access_release(lease) == -EIO);
    assert(block_access_io_begin(0, 0, 0, 512, &token) == -EIO);
    assert(block_access_io_begin(1, 0, 0, 512, &token) == (live_io ? -EIO : 0));
    if (!live_io) block_access_io_end(token);
    assert(block_access_claim(extent(1), false, &token) == (live_io ? -EIO : 0));
    if (!live_io) assert(block_access_release(token) == 0);
}

static void management_case()
{
    BlockAccessToken one, two, blocked;
    assert(block_access_management_begin(&one) == 0);
    assert(block_access_management_begin(&two) == 0 && one == two);
    current = &second;
    assert(block_access_management_begin(&blocked) == -EBUSY);
    block_access_management_end(one); // Wrong owner cannot withdraw publication.
    current = &first;
    block_access_management_end(one);
    current = &second;
    assert(block_access_management_begin(&blocked) == -EBUSY);
    current = &first;
    block_access_management_end(two);
    assert(block_access_management_begin(&one) == 0);
    block_access_abandon_owner(&first, first.tid);
    block_access_management_end(one);
    ++first.tid;
    assert(block_access_management_begin(&one) == -EIO);
}

static void scan_case()
{
    whole(0);
    current = nullptr; // Synchronous boot discovery precedes process_setup.
    BlockAccessToken scan, blocked;
    assert(block_access_scan_begin(0, &scan) == 0);
    slice(1, 0, 4096, 4096);
    current = &second;
    assert(block_access_register_slice(2, 0, 8192, 4096) == -EBUSY);
    assert(block_access_io_begin(1, 0, 0, 512, &blocked) == -EBUSY);
    current = nullptr;
    assert(block_access_release(scan) == 0);
    current = &first;
    assert(block_access_claim(extent(1), false, &blocked) == 0);
    assert(block_access_scan_begin(0, &scan) == -EBUSY);
    assert(block_access_release(blocked) == 0);
}

static void windows_case(bool global_abandonment)
{
    whole(0); whole(1); slice(2, 0, 4096, 65536);
    BlockExtent disk = extent(0);
    BlockAccessToken parent = 0, token = 0, io = 0;
    assert(block_access_claim(disk, true, &parent) == 0);
    assert(block_access_validate_owned_exclusive(parent, disk, 4096, 65536) == 0);
    assert(block_access_validate_owned_exclusive(parent, disk, 0, disk.bytes) == 0);
    assert(block_access_validate_owned_exclusive(parent, disk, disk.bytes - 512, 512) == 0);
    assert(block_access_validate_owned_exclusive(parent, disk, 0, 0) == -EINVAL);
    assert(block_access_validate_owned_exclusive(parent, disk, 1, 512) == -EINVAL);
    assert(block_access_validate_owned_exclusive(parent, disk, 0, 513) == -EINVAL);
    assert(block_access_validate_owned_exclusive(parent, disk, UINT64_MAX, 512) == -EINVAL);
    assert(block_access_validate_owned_exclusive(parent, disk, 512, UINT64_MAX - 511) == -EINVAL);
    assert(block_access_validate_owned_exclusive(parent, disk, disk.bytes - 512, 1024) == -EINVAL);
    assert(block_access_validate_owned_exclusive(0, disk, 0, 512) == -EINVAL);
    assert(block_access_validate_owned_exclusive(parent + 100000, disk, 0, 512) == -EINVAL);
    BlockExtent forged = disk;
    ++forged.generation;
    assert(block_access_validate_owned_exclusive(parent, forged, 0, 512) == -ENODEV);
    forged = disk; ++forged.physical_generation;
    assert(block_access_validate_owned_exclusive(parent, forged, 0, 512) == -ENODEV);
    forged = disk; forged.start = 512;
    assert(block_access_validate_owned_exclusive(parent, forged, 0, 512) == -ENODEV);
    assert(block_access_validate_owned_exclusive(parent, extent(2), 0, 512) == -EINVAL);
    assert(block_access_validate_owned_exclusive(parent, extent(1), 0, 512) == -EINVAL);
    current = &second;
    assert(block_access_validate_owned_exclusive(parent, disk, 0, 512) == -EPERM);
    current = nullptr;
    assert(block_access_validate_owned_exclusive(parent, disk, 0, 512) == -EPERM);
    current = &first;
    ++first.tid;
    assert(block_access_validate_owned_exclusive(parent, disk, 0, 512) == -EPERM);
    --first.tid;
    first.status = DEATH;
    assert(block_access_validate_owned_exclusive(parent, disk, 0, 512) == -EIO);
    first.status = RUNNING;
    // Borrow validation does not weaken aliases or create extra leases. A real
    // whole-device flush and a bounded window I/O remain authorized for owner.
    assert(block_access_claim(disk, true, &token) == -EBUSY);
    assert(block_access_claim(extent(2), false, &token) == -EBUSY);
    assert(block_access_register_slice(3, 0, 131072, 4096) == -EBUSY);
    assert(block_access_unregister(0) == -EBUSY);
    assert(block_access_flush_begin(0, disk.generation, &io) == 0);
    assert(block_access_validate_owned_exclusive(parent, disk, 4096, 65536) == 0);
    block_access_io_end(io);
    assert(block_access_io_begin(0, disk.generation, 4096, 512, &io) == 0);
    block_access_io_end(io);
    assert(block_access_claim(extent(1), false, &token) == 0);
    assert(block_access_validate_owned_exclusive(token, extent(1), 0, 512) == -EPERM);
    assert(block_access_release(token) == 0);
    assert(block_access_scan_begin(1, &token) == 0);
    assert(block_access_validate_owned_exclusive(token, extent(1), 0, 512) == -EPERM);
    assert(block_access_release(token) == 0);
    assert(block_access_release(parent) == 0);
    assert(block_access_validate_owned_exclusive(parent, disk, 0, 512) == -EINVAL);
    assert(block_access_claim(extent(2), true, &token) == 0);
    assert(block_access_validate_owned_exclusive(token, extent(2), 0, 512) == -EINVAL);
    assert(block_access_release(token) == 0);
    assert(block_access_unregister(0) == 0);
    whole(0);
    assert(block_access_validate_owned_exclusive(parent, disk, 0, 512) == -ENODEV);
    disk = extent(0);
    assert(block_access_claim(disk, true, &parent) == 0);
    if (global_abandonment)
    {
        current = &second;
        assert(block_access_io_begin(1, 0, 0, 512, &io) == 0);
        block_access_abandon_owner(&second, second.tid);
        current = &first;
        assert(block_access_validate_owned_exclusive(parent, disk, 0, 512) == -EIO);
    }
    else
    {
        block_access_poison(parent);
        assert(block_access_validate_owned_exclusive(parent, disk, 0, 512) == -EIO);
        assert(block_access_release(parent) == -EIO);
        assert(block_access_claim(extent(1), true, &token) == 0);
        assert(block_access_validate_owned_exclusive(token, extent(1), 0, 512) == 0);
        // A poisoned outstanding ticket also revokes a window even when its
        // ordinary parent lease itself was not the explicitly poisoned token.
        assert(block_access_io_begin(1, 0, 0, 512, &io) == 0);
        block_access_poison(io);
        assert(block_access_validate_owned_exclusive(token, extent(1), 0, 512) == -EIO);
    }
}

static void race_case()
{
    whole(0); slice(1, 0, 4096, 4096);
    std::atomic<unsigned> phase{0};
    auto wait = [&](unsigned value)
    {
        while (phase.load(std::memory_order_acquire) != value) std::this_thread::yield();
    };
    std::thread other([&]
    {
        current = &second;
        for (unsigned i = 0; i < 500; ++i)
        {
            wait(i * 4 + 1);
            BlockAccessToken lease;
            assert(block_access_claim(extent(1), true, &lease) == -EBUSY);
            assert(block_access_claim(extent(1), false, &lease) == -EBUSY);
            assert(block_access_unregister(0) == -EBUSY);
            phase.store(i * 4 + 2, std::memory_order_release);
            wait(i * 4 + 3);
            assert(block_access_claim(extent(1), true, &lease) == 0);
            phase.store(i * 4 + 4, std::memory_order_release);
            wait(i * 4 + 5);
            assert(block_access_release(lease) == 0);
            phase.store(i * 4 + 6, std::memory_order_release);
        }
    });
    for (unsigned i = 0; i < 500; ++i)
    {
        if (i) wait(i * 4 + 2);
        BlockAccessToken io;
        assert(block_access_io_begin(1, 0, 0, 512, &io) == 0);
        phase.store(i * 4 + 1, std::memory_order_release);
        wait(i * 4 + 2);
        block_access_io_end(io);
        phase.store(i * 4 + 3, std::memory_order_release);
        wait(i * 4 + 4);
        assert(block_access_io_begin(1, 0, 0, 512, &io) == -EBUSY);
        phase.store(i * 4 + 5, std::memory_order_release);
        wait(i * 4 + 6);
    }
    other.join();
}

static void capabilities_case()
{
    whole(0, 65536, false);
    slice(1, 0, 4096, 4096);
    BlockExtent stale = extent(1);
    assert(block_access_require_flush(extent(0)) == -EOPNOTSUPP);
    assert(block_access_require_flush(stale) == -EOPNOTSUPP);
    assert(block_access_unregister(0) == 0);
    whole(0, 65536, true);
    slice(1, 0, 4096, 4096);
    assert(block_access_require_flush(stale) == -ENODEV);
    assert(block_access_require_flush(extent(1)) == 0);
    BlockAccessToken lease;
    assert(block_access_claim(extent(1), true, &lease) == 0);
    block_access_poison(lease);
    assert(block_access_require_flush(extent(1)) == -EIO);
}

static void reap_case(bool live_io)
{
    whole(0); whole(1);
    bool parent_live = true;
    auto *thread = new Task{3};
    thread->parent_live = &parent_live;
    current = thread;
    BlockAccessToken held;
    if (live_io) assert(block_access_io_begin(0, 0, 0, 512, &held) == 0);
    else assert(block_access_claim(extent(0), true, &held) == 0);
    current = &second;
    // A descheduled RUNNING/WAIT task still owns its operation lifetime.
    TaskStatus live_states[] = {RUNNING, WAIT};
    for (TaskStatus status : live_states)
    {
        thread->status = status;
        block_access_reap_abandoned();
        assert(block_access_require_flush(extent(0)) == 0);
    }
    thread->status = live_io ? OUT : DEATH;
    for (unsigned reference = 0; reference < 3; ++reference)
    {
        thread->current_ref = reference == 0;
        thread->selected_ref = reference == 1;
        thread->retired_ref = reference == 2;
        block_access_reap_abandoned();
        assert(block_access_require_flush(extent(0)) == 0);
        BlockAccessToken independent;
        assert(block_access_io_begin(1, 0, 0, 512, &independent) == 0);
        block_access_io_end(independent);
    }
    thread->current_ref = thread->selected_ref = thread->retired_ref = false;
    block_access_reap_abandoned();
    assert(parent_live); // This individual terminal thread belongs to a live parent PCB.
    BlockAccessToken blocked;
    assert(block_access_io_begin(0, 0, 0, 512, &blocked) == -EIO);
    assert(block_access_io_begin(1, 0, 0, 512, &blocked) == (live_io ? -EIO : 0));
    if (!live_io) block_access_io_end(blocked);
    if (live_io) block_access_io_end(held);
    else assert(block_access_release(held) == -EIO);
    block_access_abandon_owner(thread, thread->tid);
    thread->~Task();
    thread = new (thread) Task{100}; // Same address, fresh monotonic task identity.
    current = thread;
    block_access_reap_abandoned();
    assert(block_access_io_begin(0, 0, 0, 512, &blocked) == -EIO);
    block_access_abandon_owner(thread, thread->tid);
    current = &second;
    delete thread;
    block_access_reap_abandoned(); // ASan: poisoned tombstone pointers were actually freed.
}

static void reap_management_case()
{
    whole(0);
    auto *thread = new Task{3};
    current = thread;
    BlockAccessToken token, blocked;
    assert(block_access_management_begin(&token) == 0);
    thread->status = OUT;
    thread->retired_ref = true;
    current = &second;
    block_access_reap_abandoned();
    assert(block_access_management_begin(&blocked) == -EBUSY);
    thread->retired_ref = false;
    block_access_reap_abandoned();
    assert(block_access_management_begin(&blocked) == -EIO);
    assert(block_access_io_begin(0, 0, 0, 512, &blocked) == 0); // No abandoned backend I/O.
    block_access_io_end(blocked);
    block_access_abandon_owner(thread, thread->tid);
    delete thread;
    block_access_management_end(token);
    block_access_reap_abandoned();
}

static void reap_shared_case()
{
    whole(0);
    auto *thread = new Task{3};
    current = thread;
    BlockAccessToken mounted, io;
    assert(block_access_claim(extent(0), false, &mounted) == 0);
    thread->status = DEATH;
    current = &second;
    block_access_reap_abandoned();
    block_access_abandon_owner(thread, thread->tid);
    delete thread;
    block_access_reap_abandoned();
    assert(block_access_io_begin(0, 0, 0, 512, &io) == 0);
    block_access_io_end(io);
    assert(block_access_release(mounted) == 0);
}

// Hosted platform model for the extracted actual device publication functions.
enum { DEVICE_BLOCK, DEVICE_STREAM, DEVICE_FB };
struct device_t
{
    size_t (*read)(int, uint8_t *, size_t, size_t);
    size_t (*write)(int, uint8_t *, size_t, size_t);
    int (*ioctl)(device_t *, size_t, void *);
    int type, flag;
    size_t size, sector_size, vdiskid;
    char drive_name[50];
    char *path;
};
device_t device_ctl[256];
static bool allocated[256];
static int dev_allocator;
static bool reuse_on_free, deletion_busy;
static void on_free_reuse(int);
static int id_alloc(int)
{
    assert(!host_lock_depth);
    for (unsigned i = 0; i < 256; ++i) if (!allocated[i]) { allocated[i] = true; return i; }
    return -1;
}
static void id_free(int, int id)
{
    assert(!host_lock_depth);
    allocated[id] = false;
    if (reuse_on_free) { reuse_on_free = false; on_free_reuse(id); }
}
using errno_t = int;
constexpr int EOK = 0;
static uint8_t *blk_cached_bounce[256];
static size_t blk_cached_bounce_bytes[256];
static int blk_cached_bounce_lock[256];
static int mutex_trylock(int *) { return 0; }
static void mutex_unlock(int *) {}
static void blk_free_bounce(uint8_t *, size_t) { assert(false); }
static bool nested_publication;
static size_t backend_lba, backend_calls;
size_t partition_read(int, uint8_t *, size_t, size_t);
size_t partition_write(int, uint8_t *, size_t, size_t);
static size_t backend(int, uint8_t *, size_t count, size_t lba)
{
    assert(!host_lock_depth);
    backend_lba = lba; ++backend_calls; return count;
}
static int dummy_flush(device_t *, size_t, void *) { return 0; }
static int regist_device(const char *, device_t); // Definition is extracted below.
static int devfs_register(const char *, int id)
{
    assert(!host_lock_depth);
    BlockExtent info = extent(id);
    if (nested_publication)
    {
        tcb_t saved = current;
        current = &second;
        device_t other = device_ctl[id];
        assert(regist_device(nullptr, other) == -EBUSY);
        current = saved;
    }
    if (info.device != info.physical_device)
    {
        uint8_t buffer[512];
        assert(partition_read(id, buffer, 1, 0) == 1);
        assert(backend_lba == info.start / 512); // Backend works before register returns.
    }
    return 0;
}
static int devfs_delete(const char *) { assert(!host_lock_depth); return deletion_busy ? -EBUSY : 0; }
static void partition_device_added(size_t) {}
static void write_serial_fmt(const char *, ...) {}
#include "device_glue.inc"

static void on_free_reuse(int id)
{
    device_t replacement{};
    replacement.flag = 1; replacement.type = DEVICE_BLOCK; replacement.size = 1048576;
    replacement.sector_size = 512; replacement.read = replacement.write = backend;
    std::strcpy(replacement.drive_name, "replacement");
    assert(regist_device(nullptr, replacement) == id);
}

static void glue()
{
    device_t disk{};
    disk.flag = 1; disk.type = DEVICE_BLOCK; disk.size = 1024 * 1024; disk.sector_size = 512;
    disk.read = disk.write = backend; std::strcpy(disk.drive_name, "disk0");
    disk.ioctl = dummy_flush;
    nested_publication = true;
    assert(regist_device(nullptr, disk) == 0);
    assert(block_access_require_flush(extent(0)) == -EOPNOTSUPP); // Unknown ioctl returning zero is insufficient.
    disk.size = 65536; disk.read = partition_read; disk.write = partition_write;
    std::strcpy(disk.drive_name, "disk0p0");
    assert(regist_partition_device(nullptr, disk, 0, 4096) == 1);
    assert(backend_calls == 1);
    BlockAccessToken mount;
    assert(block_access_claim(extent(1), false, &mount) == 0);
    delete_device(0);
    assert(have_vdisk(0) && allocated[0]);
    BlockAccessToken blocked;
    assert(block_access_scan_begin(0, &blocked) == -EBUSY);
    assert(block_access_release(mount) == 0);
    uint64_t old = extent(0).generation;
    deletion_busy = true;
    delete_device(0);
    BlockExtent stale;
    assert(have_vdisk(0) && allocated[0] && block_access_resolve(0, 0, &stale) == -ENODEV);
    deletion_busy = false;
    delete_device(0);
    assert(!have_vdisk(0) && !allocated[0]);
    assert(block_access_resolve(1, 0, &stale) == -ENODEV);
    disk.read = disk.write = backend; disk.size = 1024 * 1024; std::strcpy(disk.drive_name, "disk0");
    assert(regist_device(nullptr, disk) == 0);
    assert(extent(0).generation != old);
    uint8_t data[512];
    assert(partition_read(1, data, 1, 0) == 0); // Stale child cannot redirect to the reused disk ID.
    reuse_on_free = true;
    delete_device(0);
    assert(have_vdisk(0) && allocated[0] && !std::strcmp(device_ctl[0].drive_name, "replacement"));
    assert(block_access_resolve(0, 0, &stale) == 0); // No old deletion tail overwrote the new registration.
    disk.size = 1024 * 1024; disk.read = disk.write = backend;
    assert(regist_durable_block_device(nullptr, disk) == 2);
    assert(block_access_require_flush(extent(2)) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!std::strcmp(argv[1], "ranges")) ranges();
    else if (!std::strcmp(argv[1], "generation")) generation();
    else if (!std::strcmp(argv[1], "tickets")) tickets_case();
    else if (!std::strcmp(argv[1], "abandon")) abandon(true);
    else if (!std::strcmp(argv[1], "exclusive_abandon")) abandon(false);
    else if (!std::strcmp(argv[1], "management")) management_case();
    else if (!std::strcmp(argv[1], "scan")) scan_case();
    else if (!std::strcmp(argv[1], "windows")) windows_case(false);
    else if (!std::strcmp(argv[1], "window_io_abandon")) windows_case(true);
    else if (!std::strcmp(argv[1], "race")) race_case();
    else if (!std::strcmp(argv[1], "capabilities")) capabilities_case();
    else if (!std::strcmp(argv[1], "reap_lease")) reap_case(false);
    else if (!std::strcmp(argv[1], "reap_io")) reap_case(true);
    else if (!std::strcmp(argv[1], "reap_management")) reap_management_case();
    else if (!std::strcmp(argv[1], "reap_shared")) reap_shared_case();
    else if (!std::strcmp(argv[1], "glue")) glue();
    else assert(false);
    assert(!host_lock_depth);
    std::puts("block access scenario passed");
}
