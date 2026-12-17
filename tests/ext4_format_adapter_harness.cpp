// SPDX-License-Identifier: Apache-2.0
// Production format adapter/Guard/devfs identity, formatter, mutex and leases.
// Platform/VFS storage are host shims; no lease or format policy is replaced.
#include <block_access.h>
#include <fs/ext4/ext4.h>
#include <mutex.h>
#include "../OpenXJ380/driver/fs/ext4/format.h"
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

constexpr uint64_t MiB = 1024 * 1024;
constexpr size_t IOBLKSYNC = 7;
constexpr unsigned IME_FILE_MOUNT = 1, IME_FILE_WRITE = 2;
static thread_local tcb_t current;
static thread_local unsigned host_lock_depth, spin_depth;
static std::mutex metadata_lock;
static bool scheduler_enabled = true, interrupts_enabled = true;
static unsigned reads, writes, flushes, closes, accesses, allocations;
static unsigned fail_allocation, fail_write, fail_flush;
static unsigned deny_capability;
static bool fail_read, deny_access;
static int permission_error = EACCES, last_error;
static unsigned abandon_backend;
static std::unordered_map<void *, size_t> live_allocations;
static thread_control_block caller, reaper;
static mutex_t operation_lock;
struct Mount { bool io_failed = false; BlockAccessToken lease = 0; };
static Mount *mounts[16];

tcb_t get_current_task() { return current; }
bool scheduler_task_referenced(tcb_t task) { return task->referenced.load(std::memory_order_acquire); }
void scheduler_yield() { assert(!spin_depth && !host_lock_depth); std::this_thread::yield(); }
void test_relax() { std::this_thread::yield(); }
static void scheduler_sleep_ns(uint64_t ns)
{
    assert(ns == 100000 && !spin_depth && !host_lock_depth);
    std::this_thread::yield();
}
void spin_lock(spin_t *) { metadata_lock.lock(); ++spin_depth; }
void spin_unlock(spin_t *) { assert(spin_depth == 1); --spin_depth; metadata_lock.unlock(); }
static bool scheduler_is_enabled() { return scheduler_enabled; }
static uint64_t get_rflags() { return interrupts_enabled ? 1ULL << 9 : 0; }

#include "block_access_host.inc"

// Backend device layout is simulated; the production resolver itself below
// still verifies devfs, block type, pointer bounds and captured registration.
constexpr unsigned DEVICE_BLOCK = 1;
struct device_t
{
    unsigned type = DEVICE_BLOCK;
    uint64_t size = 0;
    size_t sector_size = 512, vdiskid = 0;
};
static device_t device_ctl[256];
static device_t *get_device(size_t id) { return id < 256 ? &device_ctl[id] : nullptr; }
struct device_handle { device_t *device; bool is_dir; };
using device_handle_t = device_handle *;
static int devfs_id = 23;
#include "format_devfs_identity.inc"

#include "format_context.inc"
static FormatContext *format_contexts;
static uint64_t nanoTime()
{
    static std::atomic<uint64_t> ticks{0};
    return ++ticks;
}
#include "format_guard.inc"

static int failure(int error) { if (error < 0) last_error = -error; return error; }
static bool vfs_check_access(vfs_node_t, void *, unsigned access)
{
    assert(!spin_depth && !host_lock_depth && !operation_depth && !current->ime_storage_depth);
    assert(access == IME_FILE_MOUNT || access == IME_FILE_WRITE);
    ++accesses;
    return !deny_access && access != deny_capability;
}
static int vfs_last_error() { return permission_error; }
static void vfs_child_lock() { ++spin_depth; }
static void vfs_child_unlock() { assert(spin_depth); --spin_depth; }
static void vfs_close(vfs_node_t node)
{
    assert(!spin_depth && !host_lock_depth && node->refcount > 1);
    --node->refcount;
    ++closes;
}
static void *observe_malloc(size_t size)
{
    assert(!spin_depth && !host_lock_depth);
    if (++allocations == fail_allocation) return nullptr;
    void *memory = std::malloc(size);
    assert(memory);
    assert(live_allocations.emplace(memory, size).second);
    return memory;
}
static void *observe_calloc(size_t count, size_t size)
{
    void *memory = observe_malloc(count * size);
    if (memory) std::memset(memory, 0, count * size);
    return memory;
}
static void observe_free(void *memory)
{
    assert(!spin_depth && !host_lock_depth);
    if (!memory) return;
    assert(live_allocations.erase(memory) == 1);
    std::free(memory);
}

static std::vector<uint8_t> storage;
static RegisteredDeviceHandle handles[5];
static vfs_node nodes[5];

static void observe_publication(vfs_node_t node)
{
    assert(!spin_depth && !host_lock_depth && current && current->ime_storage_depth);
    FormatContext *context = format_contexts;
    assert(context && context->device == node && context->lease && node->refcount == 2);
    assert(live_allocations.count(context) && live_allocations.count(context->workspace));
    assert(context->geometry.blocks == context->io_bytes / 4096);
}

[[noreturn]] static void discard_host_thread()
{
    // Model forced OS task removal, which deliberately runs no C++ unwinding.
    // SYS_exit terminates only this Linux thread. Join establishes quiescence
    // before the real production exit hooks see DEATH and reclaim ownership.
    syscall(SYS_exit, 0);
    std::abort();
}

static BlockAccessToken backend_ticket(vfs_node_t node, uint64_t offset, size_t size, bool flush)
{
    observe_publication(node);
    if (abandon_backend == 1) discard_host_thread();
    BlockExtent extent;
    assert(block_access_resolve_node(node, &extent) == 0);
    BlockAccessToken ticket = 0;
    int error = flush ? block_access_flush_begin(extent.device, extent.generation, &ticket) :
                        block_access_io_begin(extent.device, extent.generation, offset, size, &ticket);
    assert(!error && ticket);
    if (abandon_backend == 2) discard_host_thread();
    return ticket;
}

static size_t vfs_read(vfs_node_t node, void *buffer, uint64_t offset, size_t size)
{
    BlockAccessToken ticket = backend_ticket(node, offset, size, false);
    ++reads;
    BlockExtent extent;
    assert(block_access_resolve_node(node, &extent) == 0);
    std::memcpy(buffer, storage.data() + extent.start + offset, size);
    block_access_io_end(ticket);
    return fail_read && size ? size - 1 : size;
}
static size_t vfs_write(vfs_node_t node, void *buffer, uint64_t offset, size_t size)
{
    BlockAccessToken ticket = backend_ticket(node, offset, size, false);
    ++writes;
    BlockExtent extent;
    assert(block_access_resolve_node(node, &extent) == 0);
    size_t amount = writes == fail_write && size ? size - 1 : size;
    std::memcpy(storage.data() + extent.start + offset, buffer, amount);
    block_access_io_end(ticket);
    return amount;
}
static int vfs_ioctl(vfs_node_t node, size_t request, void *)
{
    assert(request == IOBLKSYNC);
    BlockAccessToken ticket = backend_ticket(node, 0, 0, true);
    ++flushes;
    block_access_io_end(ticket);
    return flushes == fail_flush ? -EIO : 0;
}

#include "format_callbacks.inc"
#include "format_ready.inc"
#define malloc observe_malloc
#define calloc observe_calloc
#define free observe_free
#include "format_adapter.inc"
#undef malloc
#undef calloc
#undef free
#include "format_exit.inc"

static ext4_format_options options()
{
    ext4_format_options result = {};
    for (unsigned i = 0; i < 16; ++i) result.uuid[i] = uint8_t(i + 1);
    result.time_seconds = 1793390523;
    result.journal_mib = 4;
    std::memcpy(result.label, "adapter-test", 12);
    return result;
}
static BlockExtent extent(unsigned id)
{
    BlockExtent result;
    assert(block_access_resolve(id, 0, &result) == 0);
    return result;
}
static unsigned requests() { return reads + writes + flushes; }
static void assert_clean()
{
    assert(!operation_depth && !operation_lock.owner && !format_contexts && live_allocations.empty());
    for (auto &node : nodes) assert(node.refcount == 1);
}
static void assert_claimable(unsigned id)
{
    BlockAccessToken lease = 0;
    assert(block_access_claim(extent(id), false, &lease) == 0 && lease);
    assert(block_access_release(lease) == 0);
}
static void initial(bool flush_supported = true)
{
    current = &caller;
    caller.tid = 1001;
    reaper.tid = 1002;
    mutex_create(&operation_lock, true);
    operation_initialized = true;
    storage.resize(96 * MiB, 0xa5);
    assert(block_access_register_whole(0, storage.size(), flush_supported) == 0);
    assert(block_access_publish_device(0, block_access_generation(0)) == 0);
    const uint64_t starts[] = {0, MiB, 40 * MiB, MiB, 16 * MiB};
    for (unsigned id = 0; id < 5; ++id)
    {
        if (id)
        {
            assert(block_access_register_slice(id, 0, starts[id], 32 * MiB) == 0);
            assert(block_access_publish_device(id, block_access_generation(id)) == 0);
        }
        handles[id] = {{&device_ctl[id], false}, block_access_generation(id)};
        nodes[id].size = id ? 32 * MiB : storage.size();
        device_ctl[id].size = nodes[id].size;
        device_ctl[id].vdiskid = id;
        nodes[id].handle = &handles[id].handle;
    }
}
static void expect_no_io(vfs_node_t node, const ext4_format_options *opts, int expected)
{
    unsigned before = requests();
    ext4_format_status status;
    std::memset(&status, 0x5a, sizeof(status));
    assert(ext4fs_format_node(node, opts, &status) == expected);
    // A zero-I/O format-plan rejection may still report resolved geometry.
    assert(!status.io_failed && !status.metadata_durable && !status.publication_started &&
           !status.primary_attempted && requests() == before);
    assert_clean();
}

static void success()
{
    auto opts = options();
    ext4_format_status status;
    assert(ext4fs_format_node(&nodes[1], &opts, &status) == 0);
    assert(status.bytes == 32 * MiB && status.blocks == 8192 && status.groups == 1 && status.inodes == 8192);
    assert(status.free_blocks > 6000 && status.free_blocks < 8192);
    assert(status.metadata_durable && status.publication_started && status.primary_attempted && !status.io_failed);
    assert(writes > 1500 && flushes == 5 && !reads && closes == 1 && accesses == 2);
    assert(storage[MiB + 1024 + 0x38] == 0x53 && storage[MiB + 1024 + 0x39] == 0xef);
    assert(storage[MiB - 1] == 0xa5 && storage[33 * MiB] == 0xa5);
    assert_clean();
    assert_claimable(1);
    assert_claimable(0);
    // Snapshotting before clearing an overlapping status preserves options.
    union { ext4_format_options opts; ext4_format_status status; } overlap;
    overlap.opts = opts;
    assert(ext4fs_format_node(&nodes[2], &overlap.opts, &overlap.status) == 0);
    assert(overlap.status.metadata_durable && !overlap.status.io_failed);
    assert_clean();
}

static void readiness()
{
    unsigned before = requests(), allocated = allocations, closed = closes;
    operation_initialized = false;
    assert(ext4fs_factory_ready() == -ENODEV);
    operation_initialized = true;
    assert(ext4fs_factory_ready() == 0);
    {
        Guard outer;
        assert(ext4fs_factory_ready() == -EBUSY && operation_depth == 1 && operation_lock.rcc == 1);
        {
            Guard nested;
            assert(ext4fs_factory_ready() == -EBUSY && operation_depth == 2 && operation_lock.rcc == 2);
        }
        assert(ext4fs_factory_ready() == -EBUSY && operation_depth == 1);
        current = &reaper;
        assert(ext4fs_factory_ready() == 0); // Advisory query does not reserve another owner's mutex.
        current = &caller;
    }
    assert(ext4fs_factory_ready() == 0 && !operation_depth && !caller.ime_storage_depth);
    // Even a raw same-current mutex hold, without a Guard/depth, is refused.
    assert(mutex_lock(&operation_lock) == 0);
    assert(ext4fs_factory_ready() == -EBUSY && !operation_depth && operation_lock.rcc == 1);
    assert(mutex_unlock(&operation_lock) == 0);
    operation_poisoned = true;
    assert(ext4fs_factory_ready() == -EIO);
    operation_poisoned = false;
    operations_finished = true;
    assert(ext4fs_factory_ready() == -EIO);
    operation_initialized = false;
    assert(ext4fs_factory_ready() == -ENODEV);
    operation_initialized = true;
    operations_finished = false;
    assert(ext4fs_factory_ready() == 0);
    assert(requests() == before && allocations == allocated && closes == closed);
    assert_clean();
}

static void conflicts()
{
    auto opts = options();
    for (unsigned mounted : {1U, 0U, 3U, 4U})
    {
        // A read-only mount also owns the same real long shared lease. All
        // mount kinds use this lease before their first filesystem read.
        BlockAccessToken lease;
        assert(block_access_claim(extent(mounted), false, &lease) == 0);
        unsigned before = requests();
        assert(ext4fs_format_node(&nodes[1], &opts) == -EBUSY);
        assert(requests() == before);
        assert_clean();
        assert(block_access_release(lease) == 0);
    }
    BlockAccessToken mount;
    assert(block_access_claim(extent(1), false, &mount) == 0);
    ext4_format_status status;
    assert(ext4fs_format_node(&nodes[2], &opts, &status) == 0 && status.metadata_durable);
    assert(block_access_release(mount) == 0);
    assert_clean();
    assert_claimable(0);
}

static void rejections()
{
    auto good = options();
    expect_no_io(nullptr, &good, -EINVAL);
    expect_no_io(&nodes[1], nullptr, -EINVAL);
    nodes[1].type = 0;
    expect_no_io(&nodes[1], &good, -EINVAL);
    nodes[1].type = file_block;
    current = nullptr;
    expect_no_io(&nodes[1], &good, -EWOULDBLOCK);
    current = &caller;
    scheduler_enabled = false;
    expect_no_io(&nodes[1], &good, -EWOULDBLOCK);
    scheduler_enabled = true;
    interrupts_enabled = false; // IRQ/CLI entry must never wait or allocate.
    expect_no_io(&nodes[1], &good, -EWOULDBLOCK);
    interrupts_enabled = true;
    operation_initialized = false;
    expect_no_io(&nodes[1], &good, -ENODEV);
    operation_initialized = true;
    deny_access = true;
    expect_no_io(&nodes[1], &good, -EACCES);
    permission_error = 0;
    expect_no_io(&nodes[1], &good, -EACCES);
    deny_access = false;
    deny_capability = IME_FILE_WRITE;
    expect_no_io(&nodes[1], &good, -EACCES);
    deny_capability = 0;
    assert(!allocations);
    for (unsigned mode = 0; mode < 4; ++mode)
    {
        auto bad = good;
        if (mode == 0) std::memset(bad.uuid, 0, sizeof(bad.uuid));
        if (mode == 1) bad.journal_mib = 3;
        if (mode == 2) bad.journal_mib = 33;
        if (mode == 3) bad.time_seconds = 0x380000000ULL;
        expect_no_io(&nodes[1], &bad, -EINVAL);
        assert_claimable(1);
    }
    // The production devfs resolver rejects foreign/stale/forged handles.
    nodes[1].fsid = -1;
    expect_no_io(&nodes[1], &good, -ENODEV);
    nodes[1].fsid = devfs_id;
    ++handles[1].generation;
    expect_no_io(&nodes[1], &good, -ENODEV);
    --handles[1].generation;
    handles[1].handle.device = reinterpret_cast<device_t *>(reinterpret_cast<uintptr_t>(device_ctl) + 1);
    expect_no_io(&nodes[1], &good, -ENODEV);
    handles[1].handle.device = reinterpret_cast<device_t *>(reinterpret_cast<uintptr_t>(device_ctl) +
                                                          sizeof(device_ctl) + sizeof(device_t));
    expect_no_io(&nodes[1], &good, -ENODEV);
    handles[1].handle.device = &device_ctl[1];
    device_ctl[1].type = 0;
    expect_no_io(&nodes[1], &good, -ENODEV);
    device_ctl[1].type = DEVICE_BLOCK;
    ++nodes[1].size;
    expect_no_io(&nodes[1], &good, -EINVAL);
    --nodes[1].size;
    // Resolved extents can be real devices yet fail the formatter's geometry
    // plan. Neither too-small nor unaligned devices may reach the backend.
    for (uint64_t bytes : {31 * MiB, 32 * MiB + 1})
    {
        assert(block_access_unregister(4) == 0);
        assert(block_access_register_slice(4, 0, 16 * MiB, bytes) == 0);
        handles[4].generation = block_access_generation(4);
        assert(block_access_publish_device(4, handles[4].generation) == 0);
        nodes[4].size = bytes;
        expect_no_io(&nodes[4], &good, -EINVAL);
        assert_claimable(4);
    }
    operations_finished = true;
    expect_no_io(&nodes[1], &good, -EIO);
}

static void allocation()
{
    auto opts = options();
    for (unsigned fail = 1; fail <= 2; ++fail)
    {
        allocations = 0;
        fail_allocation = fail;
        expect_no_io(&nodes[1], &opts, -ENOMEM);
        assert_claimable(1);
    }
    fail_allocation = 0;
    nodes[1].refcount = uint32_t(-1);
    assert(ext4fs_format_node(&nodes[1], &opts) == -EOVERFLOW && !requests());
    assert(live_allocations.empty() && !format_contexts && nodes[1].refcount == uint32_t(-1));
    nodes[1].refcount = 1;
    assert_clean();
    assert_claimable(1);
}

static void assert_quarantine(FormatContext *context, unsigned backend_count)
{
    assert(format_contexts == context && context->io_failed && nodes[1].refcount == 2);
    assert(live_allocations.size() == 2 && live_allocations.count(context) &&
           live_allocations.at(context->workspace) == sizeof(xjext4::FormatWorkspace));
    assert(block_access_release(context->lease) == -EIO);
    uint8_t byte = 0;
    assert(!format_read(context, 0, &byte, 1));
    assert(!format_write(context, 0, &byte, 1));
    assert(!format_flush(context));
    assert(requests() == backend_count && !closes);
    for (unsigned id : {0U, 1U, 3U, 4U})
    {
        BlockAccessToken lease = 0;
        assert(block_access_claim(extent(id), false, &lease) == -EIO && !lease);
    }
}

static void io_error(const std::string &mode)
{
    if (mode == "preflight_flush") fail_flush = 1;
    if (mode == "short_write") fail_write = 1;
    if (mode == "metadata_flush") fail_flush = 3;
    if (mode == "final_flush") fail_flush = 5;
    auto opts = options();
    ext4_format_status status;
    assert(ext4fs_format_node(&nodes[1], &opts, &status) == -EIO);
    assert(status.io_failed && status.bytes == 32 * MiB && status.blocks == 8192);
    if (mode == "preflight_flush") assert(!writes && flushes == 1 && !status.metadata_durable);
    if (mode == "short_write") assert(writes == 1 && flushes == 1 && !status.publication_started);
    if (mode == "metadata_flush") assert(flushes == 3 && !status.metadata_durable && !status.primary_attempted);
    if (mode == "final_flush")
        assert(flushes == 5 && status.metadata_durable && status.publication_started && status.primary_attempted);
    assert(!operation_has_failed());
    FormatContext *context = format_contexts;
    unsigned before = requests();
    assert_quarantine(context, before);
    fail_flush = fail_write = 0;
    assert(ext4fs_format_node(&nodes[3], &opts) == -EIO && requests() == before);
    assert(live_allocations.size() == 2 && format_contexts == context);
    assert_claimable(2);
    // A contained backend failure poisons its extent, not unrelated storage.
    assert(ext4fs_format_node(&nodes[2], &opts, &status) == 0 && !status.io_failed);
    assert(format_contexts == context && live_allocations.size() == 2 && nodes[2].refcount == 1);
}

static FormatContext *callback_context()
{
    auto *context = static_cast<FormatContext *>(observe_calloc(1, sizeof(FormatContext)));
    context->workspace = static_cast<xjext4::FormatWorkspace *>(observe_malloc(sizeof(xjext4::FormatWorkspace)));
    context->device = &nodes[1];
    context->extent = extent(1);
    context->owns_lease = true;
    context->io_bytes = context->extent.bytes;
    context->geometry.blocks = nodes[1].size / 4096;
    assert(block_access_claim(context->extent, true, &context->lease) == 0);
    ++nodes[1].refcount;
    format_contexts = context;
    return context;
}
static void callback_error(const std::string &mode)
{
    // read() is part of the adapter contract although today's formatter does
    // no readback. Publish the same real context/pin shape to exercise it.
    Guard guard;
    FormatContext *context = callback_context();
    uint8_t buffer[4] = {};
    if (mode == "short_read")
    {
        assert(format_read(context, 0, buffer, sizeof(buffer)) && reads == 1);
        fail_read = true;
        assert(!format_read(context, 0, buffer, sizeof(buffer)) && reads == 2);
    }
    if (mode == "read_bounds")
        assert(!format_read(context, UINT64_MAX, buffer, sizeof(buffer)) && !requests());
    if (mode == "write_bounds")
        assert(!format_write(context, context->extent.bytes - 1, buffer, sizeof(buffer)) && !requests());
    assert_quarantine(context, requests());
}

static void abandon(const std::string &mode)
{
    // This is an actual in-progress production adapter scope. The backend's
    // raw Linux thread exit omits all Guard/ticket destructors just as forced
    // OS removal does; no C++ longjmp/exception fakes the abandoned state.
    auto *owner_task = new thread_control_block;
    owner_task->tid = 7001;
    owner_task->referenced = true;
    auto opts = options();
    ext4_format_status status = {};
    abandon_backend = mode == "abandon_live_ticket" ? 2 : 1;
    std::thread worker([&]
    {
        current = owner_task;
        (void)ext4fs_format_node(&nodes[1], &opts, &status);
        std::abort(); // Termination must occur inside the first backend call.
    });
    worker.join();
    assert(format_contexts && !format_contexts->io_failed && !requests());
    assert(operation_lock.owner == owner_task && operation_owner == owner_task && operation_depth == 1);
    owner_task->referenced = false;
    owner_task->status = DEATH;
    current = &reaper;
    FormatContext *context = format_contexts;
    block_access_abandon_owner(owner_task, owner_task->tid);
    ext4fs_quiescent_exit();
    assert(operation_has_failed() && !operation_lock.owner && !operation_owner && !operation_depth);
    assert_quarantine(context, 0);
    assert(ext4fs_format_node(&nodes[2], &opts) == -EIO && !requests());
    BlockAccessToken ticket = 0;
    int expected = mode == "abandon_live_ticket" ? -EIO : 0;
    assert(block_access_io_begin(2, block_access_generation(2), 0, 4096, &ticket) == expected);
    if (ticket) block_access_io_end(ticket);
    // Reuse the exact TCB storage only after the production quiescent hook.
    // A new TID must never inherit old exclusive-lease ownership or unpoison it.
    owner_task->~thread_control_block();
    new (owner_task) thread_control_block;
    owner_task->tid = 7002;
    current = owner_task;
    assert(block_access_release(context->lease) == -EIO);
    assert(ext4fs_format_node(&nodes[1], &opts) == -EIO);
    ext4fs_quiescent_exit();
    assert(operation_has_failed() && format_contexts == context && nodes[1].refcount == 2 && !requests());
    delete owner_task;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const std::string mode = argv[1];
    initial(mode != "unknown_flush");
    if (mode == "unknown_flush")
    {
        auto opts = options();
        expect_no_io(&nodes[1], &opts, -EOPNOTSUPP);
        assert(!requests()); // A generic ioctl returning zero grants no capability.
        assert_claimable(1);
    }
    else if (mode == "success") success();
    else if (mode == "readiness") readiness();
    else if (mode == "conflicts") conflicts();
    else if (mode == "rejections") rejections();
    else if (mode == "allocation") allocation();
    else if (mode == "short_read" || mode == "read_bounds" || mode == "write_bounds") callback_error(mode);
    else if (mode == "abandon_before_ticket" || mode == "abandon_live_ticket") abandon(mode);
    else if (mode == "preflight_flush" || mode == "short_write" || mode == "metadata_flush" || mode == "final_flush")
        io_error(mode);
    else std::abort();
    std::printf("PASS actual format adapter: %s\n", mode.c_str());
    return 0;
}
