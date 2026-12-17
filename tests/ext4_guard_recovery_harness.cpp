// SPDX-License-Identifier: Apache-2.0
// Actual Guard/mutex bodies with observable I/O, cleanup and scheduler boundaries.
#include <mutex.h>
#include "../OpenXJ380/include/efi/root_binding.h"
#include "../OpenXJ380/include/block_access.h"
#include "../OpenXJ380/driver/fs/ext4/format.h"
#include "../OpenXJ380/driver/fs/ext4/io_cache.h"
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <new>
#include <thread>

static thread_local tcb_t current;
static thread_local unsigned spin_depth;
static std::mutex metadata_lock;
static std::atomic<unsigned> yields{0}, sleeps{0};
static void (*sleep_hook)();
static bool scheduler_enabled = true, interrupts_enabled = true;
static bool scheduler_is_enabled() { return scheduler_enabled; }
static uint64_t get_rflags() { return interrupts_enabled ? 1ULL << 9 : 0; }
static void scheduler_sleep_ns(uint64_t ns)
{
    assert(ns == 100000 && !spin_depth && scheduler_enabled && interrupts_enabled);
    assert(yields.load() > 0);
    ++sleeps;
    if (sleep_hook) sleep_hook();
    std::this_thread::yield();
}
static std::atomic<bool> watch_recovery{false};
static mutex_t operation_lock;
tcb_t get_current_task() { return current; }
bool scheduler_task_referenced(tcb_t task) { return task->referenced.load(std::memory_order_acquire); }
void scheduler_yield() { assert(!spin_depth); ++yields; std::this_thread::yield(); }
void test_relax() { std::this_thread::yield(); }

struct vfs_node
{
    size_t size = 4096, realsize = 512;
    bool is_mount = false;
    void *child = nullptr;
    unsigned refcount = 0;
};
using vfs_node_t = vfs_node *;
#include "ext4_format_context.inc"
static FormatContext *format_contexts;
static vfs_node root, device, destination;
static vfs_node_t rootdir = &root;
struct Writer
{
    bool recover = true;
    unsigned closes = 0, reclaims = 0;
    int close_result = 0;
    bool failed() const { return false; }
    int close() { ++closes; if (!close_result) recover = false; return close_result; }
    int shutdown() { return close(); }
    int reclaim_orphan(uint32_t) { ++reclaims; return 0; }
};
static constexpr size_t PAGE_SIZE = 4096;
static uint64_t clock_ns = 1;
static uint64_t nanoTime() { return clock_ns; }
static uint64_t buddy_free_page_count() { return 1 << 20; }
static uint64_t alloc_frames(size_t n)
{
    assert(!spin_depth);
    return reinterpret_cast<uint64_t>(std::malloc(n * PAGE_SIZE));
}
static void *phys_to_virt(uint64_t address) { return reinterpret_cast<void *>(address); }
static unsigned dropped_runs;
static void free_frames(uint64_t address, size_t pages)
{
    assert(!spin_depth && pages == 256);
    ++dropped_runs;
    std::free(phys_to_virt(address));
}
#include "ext4_large_reads.inc"
struct Node;
struct Mount
{
    vfs_node_t device;
    Node *handles[16] = {};
    bool io_failed = false, writable = true, writer_open = true;
    Writer *writer;
    void *workspace;
    BlockAccessToken lease = 0;
    Mount *quarantined_next = nullptr;
    bool quarantined = false;
    struct { void *data = nullptr; } storage = {}; // Current production mount workspace backing.
    xjext4::MountReadCache *read_cache = nullptr;
    LargeReadCache large_reads = {};
    struct SharedFile *shared_files = nullptr;
};
struct Node
{
    Mount *mount;
    struct { uint32_t number = 12; } inode;
    Node *next = nullptr;
    vfs_node_t node = nullptr;
    bool unlinked = true;
};
static Mount *mounts[16];
static Mount *quarantined_mounts;
void block_access_poison(BlockAccessToken) { assert(!spin_depth); }
int block_access_release(BlockAccessToken) { assert(!spin_depth); return 0; }
static constexpr unsigned page_size = xjext4::MountReadCache::kBytes;
static constexpr size_t window_size = 128 * 1024;
static uint8_t disk[LargeReadCache::kBytes + 4 * page_size];
static bool short_read, short_write;
static size_t read_bytes;
static void *read_target;
static xjext4::MountReadCache pages;
static unsigned reads, writes, flushes, closes, frees, releases, mount_past_gate;
static thread_local int last_error;
constexpr size_t IOBLKSYNC = 7;
static int failure(int error) { if (error < 0) last_error = -error; return error; }
static size_t vfs_read(vfs_node_t node, void *output, uint64_t offset, size_t size)
{
    assert(!spin_depth && node == &device && offset <= sizeof(disk) && size <= sizeof(disk) - offset);
    assert(offset <= node->size && size <= node->size - offset);
    ++reads;
    read_bytes = size;
    read_target = output;
    if (short_read) size /= 2;
    std::memcpy(output, disk + offset, size);
    return size;
}

static size_t vfs_write(vfs_node_t node, void *input, uint64_t offset, size_t size)
{
    assert(!spin_depth && node == &device && offset <= sizeof(disk) && size <= sizeof(disk) - offset);
    if (size) assert(!pages.tail_length); // Invalidate before even a failing device call.
    ++writes;
    if (short_write && size) --size;
    std::memcpy(disk + offset, input, size);
    return size;
}

static int vfs_ioctl(vfs_node_t, size_t, void *) { assert(!spin_depth); ++flushes; return 0; }
static int vfs_close(vfs_node_t) { assert(!spin_depth); ++closes; return 0; }
static bool is_virtual_fs(const char *) { return false; }
static void release(Node *node)
{
    assert(!spin_depth);
    Node *&head = node->mount->handles[node->inode.number % 16];
    assert(head == node);
    head = node->next;
    ++releases;
}
static bool inode_is_open(Mount *, uint32_t) { return false; }
static int prune_shared_files(Mount *mount) { assert(!mount->shared_files); return 0; }
static bool shared_mount_busy(Mount *mount) { return mount->shared_files != nullptr; }
static int refresh(Mount *, uint32_t) { return 0; }
static int mutation_result(Mount *, int error) { return failure(error); }
static void vfs_child_lock() { ++spin_depth; }
static void vfs_child_unlock() { assert(spin_depth); --spin_depth; }
static void observe_free(void *) { assert(!spin_depth); ++frees; }

#include "ext4_guard_production.inc"
#include "ext4_guard_io.inc"
#include "ext4_guard_mutable.inc"
#define free observe_free
#include "ext4_guard_destroy.inc"
#undef free
#include "ext4_guard_finalize.inc"
#include "ext4_guard_prepare_unmount.inc"
#include "ext4_guard_unmount.inc"
#include "ext4_guard_mount_gate.inc"
#include "ext4_guard_exit.inc"
#include "ext4_guard_finish.inc"

void spin_lock(spin_t *) { metadata_lock.lock(); ++spin_depth; }
void spin_unlock(spin_t *)
{
    assert(spin_depth == 1);
    // A recoverer may never expose UNLOCKED to another waiter before its
    // Guard receives the recovery notification and poisons the old state.
    if (watch_recovery && operation_lock.state == MUTEX_UNLOCKED && !operation_lock.owner)
        assert(operation_has_failed());
    --spin_depth;
    metadata_lock.unlock();
}

static thread_control_block owner, first, second, reaper;
static Writer writer;
static uint8_t workspace[128];
static Mount mount{&device, {}, false, true, true, &writer, workspace};

static void reset()
{
    assert(!spin_depth && !operation_depth && !operation_lock.owner);
    watch_recovery = false;
    mutex_create(&operation_lock, true);
    operation_initialized = true;
    operation_poisoned = false;
    operations_finished = false;
    finish_result = 0;
    quarantined_mounts = nullptr;
    format_contexts = nullptr;
    operation_owner = nullptr;
    operation_depth = 0;
    operation_handoff = false;
    read_waiting = false;
    read_start = 0;
    clock_ns = 1;
    mount = {&device, {}, false, true, true, &writer, workspace};
    device.size = sizeof(disk);
    device.realsize = 512;
    std::memset(disk, 0x5a, sizeof(disk));
    pages.reset();
    short_read = short_write = false;
    writer = {};
    for (auto &entry : mounts) entry = nullptr;
    mounts[0] = &mount;
    for (tcb_t task : {&owner, &first, &second, &reaper})
    {
        task->status = RUNNING;
        task->referenced = false;
        task->ime_storage_depth = 0;
    }
    current = &owner;
    reads = writes = flushes = closes = frees = releases = mount_past_gate = 0;
    yields = 0;
    sleeps = 0;
}

static void discard_abandoned(Guard *guard) { ::operator delete(guard); }

static void warm_mount_cache(unsigned block_size = page_size)
{
    assert(operation_lock.owner == current && !reads);
    pages.reset();
    mount.read_cache = &pages;
    static xjext4::ReadCache transaction;
    uint8_t page[page_size];
    for (unsigned attempt = 0; attempt < 2; ++attempt)
    {
        // Evict the upper cache so the second lookup must hit the mount copy.
        transaction.reset();
        assert(transaction.read(read_device, &mount, device.size, block_size, 0, page, sizeof(page)));
        assert(read_target != page);
        assert(reads == 1 && !std::memcmp(page, disk, sizeof(page)));
        std::memset(page, 0, sizeof(page));
    }
}

static void cached_write_failure()
{
    reset();
    Guard guard;
    warm_mount_cache();
    uint8_t page[page_size];
    const uint8_t patch[] = {0x11, 0x22};
    assert(write_device(&mount, 13, patch, sizeof(patch)));
    assert(read_device(&mount, 0, page, sizeof(page)) && reads == 2 && page[13] == 0x11 && page[14] == 0x22);
    assert(read_device(&mount, page_size, page, sizeof(page)) && reads == 3);

    // The device can accept a prefix and still fail. Its page must be
    // invalidated, and even an unrelated clean hit must now fail closed.
    short_write = true;
    assert(!write_device(&mount, 0, patch, sizeof(patch)) && mount.io_failed && !operation_has_failed());
    assert(writes == 2 && disk[0] == 0x11 && disk[1] == 0x5a);
    auto unavailable = [](void *, uint64_t, void *, size_t) { return false; };
    assert(!pages.read(unavailable, nullptr, 0, page, sizeof(page)));
    assert(pages.read(unavailable, nullptr, page_size, page, sizeof(page)));
    assert(!read_device(&mount, page_size, page, sizeof(page)) && reads == 3);
    assert(!write_device(&mount, 0, patch, sizeof(patch)) && !flush_device(&mount) && writes == 2 && !flushes);
    destroy(&mount);
    assert(mount.quarantined && mount.read_cache == &pages && !frees && !closes && !writer.closes);
}

static void cached_extent_reads()
{
    reset();
    Guard guard;
    mount.read_cache = &pages;
    for (size_t i = 0; i < sizeof(disk); ++i) disk[i] = uint8_t(i * 37 + i / page_size);
    constexpr size_t base = 2 * page_size, length = 3 * page_size + 37;
    static uint8_t output[window_size + 2];
    // Zero backend bytes means a cache hit. The byte following the result must
    // never receive sector padding, even on the largest eligible request.
    auto check = [&](size_t offset, size_t bytes, size_t backend_bytes)
    {
        const auto before = reads;
        std::memset(output, 0x79, bytes + 1);
        assert(read_device(&mount, offset, output, bytes));
        assert(reads == before + (backend_bytes != 0));
        if (backend_bytes) assert(read_bytes == backend_bytes);
        assert(!std::memcmp(output, disk + offset, bytes) && output[bytes] == 0x79);
    };
    for (unsigned sector : {512U, 1024U, 2048U, 4096U})
    {
        pages.reset();
        device.realsize = sector;
        check(base, length, 3 * page_size + sector);
        assert(read_target != output);
        std::memset(output, 0xff, length); // Simulate a caller overwriting its private mapping.
        check(base, length, 0);
        check(base + 17, length - 17, 0);
        check(base + page_size, 2 * page_size, 0);
        // Neither the one-page cache nor a short request borrows the window.
        check(base, page_size, page_size);
        check(base, page_size, 0);
        check(base, 29, 29);
        check(base + 1, page_size, page_size);
        check(base, length, 0);
        check(base, length + 1, 3 * page_size + sector);
    }
    pages.reset();
    device.realsize = 512;
    check(base + 512, page_size + 512, page_size + 512);
    check(base + 512, page_size + 512, 0);
    pages.reset();
    assert(pages.read(read_uncached, &mount, base, output, length));
    assert(read_bytes == length && !pages.tail_length);
    check(base, window_size - 1, window_size);
    check(base, window_size - 1, 0);
    check(base, window_size, window_size); // Whole-page streams bypass on a miss.
    check(base, window_size + 1, window_size + 1);
    check(base, window_size - 1, 0);
    pages.reset();
    for (unsigned attempt = 0; attempt < 2; ++attempt)
    {
        check(base + 1, length, length);
        check(base, 2 * page_size, 2 * page_size);
        check(base, window_size + 1, window_size + 1);
    }

    // Missing/invalid geometry and an otherwise valid read whose rounded
    // sector would cross the device end retain the original request length.
    for (unsigned invalid : {0U, 256U, 768U, 1536U, 8192U})
    {
        device.realsize = invalid;
        check(base, length, length);
        check(base, length, length);
    }
    device.realsize = 512;
    device.size = base + length;
    check(base, length, length);
    check(base, length, length);
    const auto before = reads;
    assert(!read_device(&mount, base, output, length + 1) && reads == before && !mount.io_failed);
    assert(!read_device(&mount, UINT64_MAX - 17, output, length) && reads == before && !mount.io_failed);
    device.size = base + 3 * page_size + 512;
    check(base, length, 3 * page_size + 512);
    pages.invalidate(base, 0);
    check(base, length, 0);
    const uint8_t patch[] = {0x11, 0x22};
    assert(write_device(&mount, 0, patch, sizeof(patch)));
    check(base, length, 3 * page_size + 512); // A disjoint write also retires the window.
    assert(write_device(&mount, base + 11, patch, sizeof(patch)));
    check(base, length, 3 * page_size + 512);
    assert(output[11] == patch[0] && output[12] == patch[1]);
    short_write = true;
    assert(!write_device(&mount, base, patch, sizeof(patch)) && mount.io_failed && !pages.tail_length);
}

static void failed_extent_fill()
{
    reset();
    Guard guard;
    mount.read_cache = &pages;
    uint8_t output[page_size + 31];
    assert(read_device(&mount, 0, output, sizeof(output)) && pages.tail_length == sizeof(output));
    short_read = true;
    std::memset(output, 0x7b, sizeof(output));
    assert(!read_device(&mount, 2 * page_size, output, sizeof(output)));
    assert(reads == 2 && mount.io_failed && !pages.tail_length && !operation_has_failed());
    for (uint8_t value : output) assert(value == 0x7b);
    // A partial fill must neither publish its own bytes nor leave a stale tag
    // pointing at the buffer it just modified. The poisoned mount stays closed.
    assert(!read_device(&mount, 0, output, sizeof(output)) && reads == 2);
    assert(!read_device(&mount, 2 * page_size, output, sizeof(output)) && reads == 2);
}

static void large_mapping_lifetime()
{
    static uint8_t output[LargeReadCache::kBytes];
    constexpr uint64_t offset = 3 * page_size;
    for (bool fail : {false, true})
    {
        reset();
        Guard guard;
        mount.read_cache = &pages;
        for (int i = 0; i < 3; ++i) assert(read_device(&mount, offset, output, sizeof(output)));
        assert(reads == 2 && read_target != output);
        assert(!read_device(&mount, offset + 2 * page_size, output, sizeof(output)) && !mount.io_failed);
        const uint8_t patch[] = {0x36, 0x38};
        assert(write_device(&mount, 0, patch, sizeof(patch)));
        assert(read_device(&mount, offset, output, sizeof(output)) && reads == 2);
        short_write = fail;
        assert(write_device(&mount, offset + 33, patch, sizeof(patch)) != fail);
        unsigned before = dropped_runs;
        if (fail)
        {
            assert(mount.io_failed && !read_device(&mount, offset, output, sizeof(output)));
            for (const auto &slot : mount.large_reads.slots) assert(!slot.use);
            destroy(&mount);
            assert(mount.quarantined && dropped_runs == before);
            mount.large_reads.release(); // The host device has no outstanding DMA.
        }
        else
        {
            assert(read_device(&mount, offset, output, sizeof(output)) && reads == 3 && output[33] == patch[0]);
            destroy(&mount);
        }
        assert(dropped_runs == before + 1);
    }
}

static void test_wait_policy(bool scheduler, bool interrupts)
{
    reset();
    scheduler_enabled = scheduler;
    interrupts_enabled = interrupts;
    std::atomic<bool> acquired{false};
    std::thread waiter;
    {
        Guard owner_guard;
        assert(!yields && !sleeps);
        waiter = std::thread([&] {
            current = &first;
            Guard guard;
            assert(operation_owner == &first && !operation_has_failed());
            acquired = true;
        });
        while (yields.load() + sleeps.load() < 20) std::this_thread::yield();
        assert(!acquired);
        if (scheduler && interrupts)
            assert(yields == 1 && sleeps > 0);
        else
            assert(yields >= 20 && !sleeps);
    }
    waiter.join();
    assert(acquired && !operation_owner && !operation_lock.owner && !first.ime_storage_depth);
    scheduler_enabled = interrupts_enabled = true;
}

static void test_read_handoff()
{
    reset();
    // Freeze the clock and park all three waiters. Resume the two queued
    // writers first, so only a retry inside the loop can let the reader in.
    static std::atomic<unsigned> parked{0}, deferred{0};
    static std::atomic<bool> released{false}, finished{false};
    sleep_hook = [] {
        if (current == &first)
        {
            parked |= 1;
            while (deferred.load() != 6) std::this_thread::yield();
            return;
        }
        unsigned bit = current == &second ? 2 : 4;
        if (!(parked.fetch_or(bit) & bit))
        {
            while (!released) std::this_thread::yield();
            return;
        }
        deferred |= bit;
        while (!finished) std::this_thread::yield();
    };
    auto write = [](tcb_t task) {
        current = task;
        Guard writer;
        assert(finished && operation_owner == task && !operation_has_failed());
    };
    std::thread reader, a, b;
    {
        Guard owner_guard;
        a = std::thread(write, &second);
        b = std::thread(write, &reaper);
        reader = std::thread([] {
            current = &first;
            for (int i = 0; i < 8; ++i)
            {
                Guard read(Guard::Read);
                assert(operation_owner == &first && !operation_has_failed());
            }
            finished = true;
        });
        while (parked.load() != 7) std::this_thread::yield();
        Guard nested;
        assert(operation_depth == 2 && !deferred);
    }
    released = true;
    reader.join();
    a.join();
    b.join();
    sleep_hook = nullptr;

    // No live reader has to release a ticket. Even a permanently fresh
    // timestamp permits only a bounded number of sleeps per acquisition.
    unsigned before = sleeps;
    { Guard writer; }
    assert(sleeps == before + 16);
    before = sleeps;
    clock_ns += kReadHandoffNs;
    { Guard writer; }
    assert(sleeps == before && !read_start);

    // Only a full outer release can start a fresh window. A reader that
    // disappeared while the owner waited on disk cannot pin future writes.
    {
        Guard writer;
        read_waiting = true;
        clock_ns += 10000000;
        { Guard nested; }
        assert(!read_start && read_waiting);
    }
    assert(read_start == clock_ns && !read_waiting);
    scheduler_enabled = false;
    { Guard writer; }
    scheduler_enabled = true;
    interrupts_enabled = false;
    { Guard writer; }
    interrupts_enabled = true;
    { Guard reader(Guard::Read); }
    assert(sleeps == before);
    clock_ns += kReadHandoffNs;
    { Guard writer; }
    assert(sleeps == before && !read_start);
}

static void test_writer_handoff()
{
    reset();
    // Hold a sleeping reader off CPU until the writer tries to reenter.
    // A recursive acquisition by the current owner must remain immediate.
    static std::atomic<bool> reader_waiting, retry, finished;
    sleep_hook = [] {
        if (current == &first)
        {
            reader_waiting = true;
            while (!retry) std::this_thread::yield();
        }
        else
        {
            assert(current == &owner && !operation_depth);
            retry = true;
            while (!finished) std::this_thread::yield();
        }
    };
    std::thread reader;
    {
        Guard writer;
        reader = std::thread([] {
            current = &first;
            { Guard read; assert(operation_owner == &first); }
            finished = true;
        });
        while (!reader_waiting) std::this_thread::yield();
        Guard nested;
        assert(operation_depth == 2 && !retry);
    }
    {
        Guard writer;
        assert(finished && operation_owner == &owner && !operation_has_failed());
    }
    reader.join();
    sleep_hook = nullptr;
    // No new delays once the contender has made progress.
    unsigned before = sleeps;
    { Guard uncontended; }
    assert(sleeps == before);
}

int main()
{
    operation_initialized = false;
    assert(ext4fs_finish_all() == 0);
    ext4fs_quiescent_exit();
    assert(!operation_has_failed());
    test_wait_policy(true, true);
    test_wait_policy(false, true);
    test_wait_policy(true, false);
    test_writer_handoff();
    test_read_handoff();
    reset();
    {
        Guard outer;
        assert(operation_depth == 1 && owner.ime_storage_depth == 1);
        {
            Guard nested;
            assert(operation_depth == 2 && operation_lock.rcc == 2 && owner.ime_storage_depth == 2);
            char bytes[8] = {};
            assert(read_device(&mount, 0, bytes, sizeof(bytes)) && write_device(&mount, 0, bytes, sizeof(bytes)) &&
                   flush_device(&mount));
        }
        assert(operation_depth == 1 && operation_lock.rcc == 1);
    }
    assert(!operation_has_failed() && !operation_owner && !operation_lock.owner && !owner.ime_storage_depth);
    writer.close_result = -EBUSY;
    Node handle = {};
    handle.mount = &mount;
    assert(prepare_unmount(&handle) == -EBUSY && mount.writer_open && !mount.io_failed && writer.recover);
    writer.close_result = 0;
    Node orphan = {};
    orphan.mount = &mount;
    orphan.inode.number = 15;
    vfs_node live;
    live.refcount = 1;
    orphan.node = &live;
    mount.handles[12] = &handle;
    mount.handles[15] = &orphan;
    assert(prepare_unmount(&handle) == -EBUSY && writer.closes == 1 && mount.writer_open);
    live.refcount = 0;
    assert(!prepare_unmount(&handle) && writer.closes == 2 && !mount.writer_open);
    destroy(&mount);
    assert(releases == 2 && !mount.handles[12] && !mount.handles[15]);

    // Contiguous 1 KiB and 2 KiB blocks can reach the mount cache as a
    // single 4 KiB read with a caller-owned destination, bypassing the LRU.
    for (unsigned block_size : {1024U, 2048U})
    {
        reset();
        Guard guard;
        warm_mount_cache(block_size);
        short_read = true;
        uint8_t page[page_size] = {};
        assert(!read_device(&mount, page_size, page, sizeof(page)) && mount.io_failed && reads == 2);
        for (uint8_t value : page) assert(!value);
    }
    cached_write_failure();
    cached_extent_reads();
    failed_extent_fill();
    large_mapping_lifetime();
    reset();
    Guard *abandoned = new Guard;
    warm_mount_cache();
    __atomic_store_n(&owner.status, DEATH, __ATOMIC_RELEASE);
    owner.referenced = true; // Selected/retired CPU references prevent stealing.
    std::atomic<bool> entered{false};
    std::thread waiter([&]
    {
        current = &first;
        Guard guard;
        assert(operation_has_failed() && mount.io_failed);
        uint8_t page[page_size] = {};
        assert(!read_device(&mount, 0, page, sizeof(page)) && !page[0] && reads == 1);
        entered = true;
    });
    while (sleeps.load() + yields.load() < 20) std::this_thread::yield();
    assert(yields == 1 && !entered && !operation_has_failed());
    owner.referenced = false;
    waiter.join();
    assert(entered && !operation_owner && !operation_lock.owner && !first.ime_storage_depth);
    discard_abandoned(abandoned);

    reset();
    abandoned = new Guard;
    __atomic_store_n(&owner.status, OUT, __ATOMIC_RELEASE);
    // Model the tiny window after mutex acquisition and before Guard publishes
    // its tripwire. Atomic ownership transfer must still notify the winner.
    operation_owner = nullptr;
    operation_depth = 0;
    watch_recovery = true;
    std::atomic<bool> start{false};
    std::atomic<unsigned> observed{0};
    auto contend = [&](tcb_t task)
    {
        current = task;
        while (!start.load()) std::this_thread::yield();
        Guard guard;
        assert(operation_has_failed() && mount.io_failed);
        ++observed;
    };
    std::thread first_waiter(contend, &first), second_waiter(contend, &second);
    start = true;
    first_waiter.join();
    second_waiter.join();
    watch_recovery = false;
    assert(observed == 2 && !operation_depth && !operation_owner && !operation_lock.owner);
    discard_abandoned(abandoned);

    reset();
    process_control_block departed;
    owner.parent_group = &departed;
    abandoned = new Guard;
    owner.status = DEATH;
    assert(mutex_abort_for_process(&operation_lock, &departed));
    current = &first;
    {
        Guard notification_lost;
        assert(operation_has_failed() && mount.io_failed && operation_lock.rcc == 1);
    }
    assert(!operation_owner && !operation_depth && !operation_lock.owner);
    discard_abandoned(abandoned);

    reset();
    alignas(thread_control_block) unsigned char storage[sizeof(thread_control_block)];
    tcb_t victim = new (storage) thread_control_block;
    current = victim;
    Guard *outer = new Guard, *inner = new Guard;
    victim->status = DEATH;
    victim->referenced = false;
    current = &reaper;
    ext4fs_quiescent_exit();
    assert(operation_has_failed() && mount.io_failed && !operation_owner && !operation_depth && !operation_lock.owner);
    victim->~thread_control_block();
    victim = new (storage) thread_control_block; // TCB address reuse cannot retain a stale mutex owner.
    current = victim;
    {
        Guard reused;
        assert(operation_lock.owner == victim && operation_lock.rcc == 1 && operation_depth == 1);
    }
    assert(!operation_lock.owner && !operation_owner);
    victim->~thread_control_block();
    current = &reaper;
    discard_abandoned(inner);
    discard_abandoned(outer);
    char bytes[8] = {};
    unsigned backend = reads + writes + flushes;
    assert(!read_device(&mount, 0, bytes, sizeof(bytes)) && !write_device(&mount, 0, bytes, sizeof(bytes)) &&
           !flush_device(&mount) && reads + writes + flushes == backend);
    assert(mount_volume("/block", &destination, true) == -EIO && !mount_past_gate);
    handle.mount = &mount;
    mount.handles[12] = &handle;
    assert(finalize_node(&handle, nullptr) == -EIO && !releases && !writer.reclaims);
    assert(unmount_checked(&handle) == -EIO && mounts[0] == &mount && !frees && !closes);
    destroy(&mount);
    assert(!writer.closes && writer.recover && mount.writer_open && !frees && !closes &&
           mount.workspace == workspace && mount.handles[12] == &handle);
    Mount unpublished{&device, {}, false, true, true, &writer, workspace};
    destroy(&unpublished);
    assert(unpublished.io_failed && !frees && !closes && writer.recover);

    reset();
    {
        Guard fill;
        warm_mount_cache();
    }
    assert(mutex_destroy(&operation_lock) == 0);
    {
        Guard failed;
        assert(operation_has_failed() && !mount.io_failed && !operation_lock.owner && !operation_depth);
    }
    // Failed acquisition sets only the atomic latch, never unlocks a mutex it
    // did not acquire, and leaves publication until a successful owner exists.
    assert(operation_lock.state == MUTEX_DESTROYED);
    // The global latch alone must prevent a warmed hit, even before the
    // failure has been published on the individual mount.
    uint8_t page[page_size] = {};
    assert(!read_device(&mount, 0, page, sizeof(page)) && mount.io_failed && !page[0] && reads == 1);
    mount.io_failed = false;
    assert(mutable_mount(&mount) == -EIO && mount.io_failed);
    mount.io_failed = false;
    handle.mount = &mount;
    assert(prepare_unmount(&handle) == -EIO && mount.io_failed && !writer.closes && mount.writer_open);
    backend = reads + writes + flushes;
    assert(!read_device(&mount, 0, bytes, sizeof(bytes)) && !write_device(&mount, 0, bytes, sizeof(bytes)) &&
           !flush_device(&mount) && reads + writes + flushes == backend && mount.io_failed);
    assert(mount_volume("/block", &destination, true) == -EIO && !mount_past_gate);
    destroy(&mount);
    assert(!writer.closes && writer.recover && !frees && !closes);
    assert(ext4fs_finish_all() == -EIO && !operations_finished && !writer.closes);

    reset();
    assert(ext4fs_finish_all() == 0 && operations_finished && !mount.writer_open && mount.io_failed);
    assert(writer.closes == 1 && !writer.recover && !frees && !closes && mount.workspace == workspace);
    assert(ext4fs_finish_all() == 0 && writer.closes == 1);
    assert(mount_volume("/block", &destination, true) == -EIO && !mount_past_gate);
    backend = reads + writes + flushes;
    assert(!read_device(&mount, 0, bytes, sizeof(bytes)) && !write_device(&mount, 0, bytes, sizeof(bytes)) &&
           !flush_device(&mount) && reads + writes + flushes == backend);

    reset();
    writer.close_result = -EIO;
    assert(ext4fs_finish_all() == -EIO && operations_finished && mount.writer_open && mount.io_failed);
    assert(writer.closes == 1 && writer.recover && !frees && !closes);
    assert(ext4fs_finish_all() == -EIO && writer.closes == 1);

    reset();
    mount.writable = false;
    assert(ext4fs_finish_all() == 0 && mount.io_failed && !writer.closes);
    return 0;
}
