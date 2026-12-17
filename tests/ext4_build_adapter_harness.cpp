// SPDX-License-Identifier: Apache-2.0
// Reuse platform/backend seams; adapter/import/format/guard/leases are actual.
#include <installer/ext4_import.h>
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <fstream>
#include <algorithm>
#include <cstdarg>
#define main original_format_adapter_main
#include "ext4_format_adapter_harness.cpp"
#undef main

static void write_serial_fmt(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
}

#include "build_context.inc"
#define malloc observe_malloc
#define calloc observe_calloc
#define free observe_free
#include "build_adapter.inc"
#undef malloc
#undef calloc
#undef free

static std::vector<uint8_t> input;
static bool use_window;
static BlockAccessWindow window;
static std::vector<uint8_t> source_data;
static xjpak2::DataReader source_reader{};
static unsigned source_calls, source_fail_at, source_failure_requests;
static bool source_failed;

static int source_read(void *, uint64_t offset, void *output, size_t bytes)
{
    assert(!source_failed && bytes && bytes <= 131072);
    assert(!spin_depth && !host_lock_depth && scheduler_enabled && interrupts_enabled);
    assert(current && current->ime_storage_depth); // Reaper-safe published storage operation.
    assert(format_contexts && live_allocations.count(format_contexts));
    assert(offset <= source_data.size() && bytes <= source_data.size() - offset);
    if (++source_calls == source_fail_at)
    {
        source_failed = true; source_failure_requests = requests(); return -EIO;
    }
    std::memcpy(output, source_data.data() + offset, bytes);
    return 0;
}

static int build(ext4_build_status &status)
{
    auto opts = options();
    const auto *source = source_reader.read ? &source_reader : nullptr;
    return use_window ? ext4fs_build_window(&window, &opts, input.data(), input.size(), &status, nullptr, source) :
                        ext4fs_build_node(&nodes[1], &opts, input.data(), input.size(), &status, source);
}

static bool inspect_read(void *, uint64_t offset, void *output, size_t bytes)
{
    if (offset > 32 * MiB || bytes > 32 * MiB - offset) return false;
    std::memcpy(output, storage.data() + MiB + offset, bytes);
    return true;
}

static void inspect_tree()
{
    xjext4::Volume volume;
    assert(volume.mount(inspect_read, nullptr, 32 * MiB) == 0);
    xjext4::Inode root, file, alias, directory, data, symbolic;
    assert(volume.read_inode(2, root) == 0);
    assert((root.mode & 07777) == 0751 && root.uid == 123 && root.gid == 456);
    assert(root.mtime == uint64_t(int64_t(-17)) && root.mtime_nsec == 123);
    assert(volume.lookup(root, "file", file) == 0 && volume.lookup(root, "alias", alias) == 0);
    assert(file.number == alias.number && file.links == 2);
    assert(file.uid == 123 && file.gid == 456 && (file.mode & 07777) == 0600);
    assert(volume.lookup(root, "dir", directory) == 0 && volume.lookup(directory, "data", data) == 0);
    assert(directory.mtime == 10413792000ULL && data.mtime == 10413792000ULL &&
           data.mtime_nsec == 987654321);
    assert(data.size == 11000 && data.uid == 123 && data.gid == 456 && (data.mode & 07777) == 0640);
    std::vector<uint8_t> bytes(11000);
    size_t done = 0;
    assert(volume.read(data, 0, bytes.data(), bytes.size(), done) == 0 && done == bytes.size());
    for (size_t i = 0; i < bytes.size(); ++i) assert(bytes[i] == uint8_t((i * 73 + 31) % 251));
    bytes.resize(600);
    assert(volume.get_xattr(data.number, "user.binary", bytes.data(), bytes.size(), done) == 0 && done == 600);
    for (size_t i = 0; i < bytes.size(); ++i)
        assert(bytes[i] == (i % 3 == 0 ? 0 : i % 3 == 1 ? 0xff : 0x55));
    for (const char *name : {"self", "dangling"})
    {
        assert(volume.lookup(root, name, symbolic) == 0 && (symbolic.mode & 0170000) == 0120000);
        const std::string target = std::string(name) == "self" ? "/self" : "/missing";
        bytes.resize(target.size());
        assert(volume.read(symbolic, 0, bytes.data(), bytes.size(), done) == 0 && done == bytes.size());
        assert(std::memcmp(bytes.data(), target.data(), bytes.size()) == 0);
    }
    assert(storage[MiB - 1] == 0xa5 && storage[33 * MiB] == 0xa5);
}

static void successful_build(bool whole_claimable = true)
{
    ext4_build_status status;
    assert(build(status) == 0);
    assert(status.import_started && status.import_complete && !status.quarantined && !status.import_io_failed);
    assert(status.format.metadata_durable && !status.format.io_failed && status.required_inodes == 5);
    assert(status.imported_objects == 5 && status.written_bytes == 11013);
    assert_clean();
    if (whole_claimable) assert_claimable(0);
    inspect_tree();
}

static void reject_build()
{
    ext4_build_status status;
    auto opts = options();
    auto expect = [&](int expected)
    {
        unsigned before = requests();
        assert(build(status) == expected && requests() == before);
        assert_clean();
    };
    input.back() ^= 1;
    expect(-EINVAL);
    input.back() ^= 1;
    // Never write output status through the caller's immutable package span.
    auto original = input;
    assert(ext4fs_build_node(&nodes[1], &opts, input.data(), input.size(),
                             reinterpret_cast<ext4_build_status *>(input.data())) == -EINVAL);
    assert(input == original && !requests());
    assert(ext4fs_build_node(&nodes[1], &opts, reinterpret_cast<void *>(uintptr_t(-16)), 32, &status) == -EINVAL);
    assert(!requests());
    deny_access = true;
    expect(-EACCES);
    deny_access = false;
    scheduler_enabled = false;
    expect(-EWOULDBLOCK);
    scheduler_enabled = true;
    interrupts_enabled = false;
    expect(-EWOULDBLOCK);
    interrupts_enabled = true;
    ++handles[1].generation;
    expect(-ENODEV);
    --handles[1].generation;
    opts.journal_mib = 3;
    assert(ext4fs_build_node(&nodes[1], &opts, input.data(), input.size(), &status) == -EINVAL && !requests());
    uint8_t legacy[16] = {'X', 'J', 'P', 'A', 'K', '1', '0', 0};
    opts = options();
    assert(ext4fs_build_node(&nodes[1], &opts, legacy, sizeof(legacy), &status) == -EOPNOTSUPP && !requests());
    assert_clean();
}

static void allocation_build()
{
    ext4_build_status status;
    for (unsigned failed = 1; failed <= 8; ++failed)
    {
        allocations = 0;
        fail_allocation = failed;
        assert(build(status) == -ENOMEM && !requests());
        assert_clean();
        assert_claimable(1);
    }
    fail_allocation = 0;
    nodes[1].refcount = uint32_t(-1);
    assert(build(status) == -EOVERFLOW && !requests());
    nodes[1].refcount = 1;
    assert_clean();
    assert_claimable(1);
}

static void conflict_build()
{
    ext4_build_status status;
    for (unsigned id : {0U, 1U, 3U, 4U})
    {
        BlockAccessToken lease;
        assert(block_access_claim(extent(id), false, &lease) == 0);
        assert(build(status) == -EBUSY && !requests());
        assert_clean();
        assert(block_access_release(lease) == 0);
    }
    BlockAccessToken sibling;
    assert(block_access_claim(extent(2), false, &sibling) == 0);
    successful_build(false);
    assert(block_access_release(sibling) == 0);
}

static void quarantined_build(const std::string &mode)
{
    if (mode == "format_io") fail_flush = 1;
    if (mode == "import_read") fail_read = true;
    if (mode == "import_flush") fail_flush = 6;
    ext4_build_status status;
    assert(build(status) == -EIO);
    assert(status.quarantined && status.format.io_failed);
    auto *context = reinterpret_cast<BuildContext *>(format_contexts);
    assert(context && context->format.io_failed && nodes[1].refcount == 2);
    assert(context->storage.data && live_allocations.count(context->storage.data));
    assert(live_allocations.size() == 8 && live_allocations.count(context) && !closes);
    unsigned before = requests();
    assert(block_access_release(context->format.lease) == -EIO);
    assert(build(status) == -EIO && requests() == before && live_allocations.size() == 8);
    for (unsigned id : {0U, 1U, 3U, 4U})
    {
        BlockAccessToken lease = 0;
        assert(block_access_claim(extent(id), false, &lease) == -EIO && !lease);
    }
    assert_claimable(2);
}

static void abandoned_build(const std::string &mode)
{
    auto *owner_task = new thread_control_block;
    owner_task->tid = 2001;
    abandon_backend = mode == "abandon_live_ticket" ? 2 : 1;
    std::thread owner_thread([&]()
    {
        current = owner_task;
        ext4_build_status status;
        (void)build(status);
        std::abort();
    });
    owner_thread.join();
    current = &reaper;
    owner_task->status = DEATH;
    block_access_abandon_owner(owner_task, owner_task->tid);
    ext4fs_quiescent_exit();
    assert(operation_has_failed());
    auto *context = reinterpret_cast<BuildContext *>(format_contexts);
    assert(context && context->format.io_failed && nodes[1].refcount == 2);
    assert(context->storage.data && live_allocations.count(context->storage.data));
    assert(live_allocations.size() == 8 && live_allocations.count(context));
    assert(block_access_release(context->format.lease) == -EIO && !requests());
    owner_task->~thread_control_block();
    new (owner_task) thread_control_block;
    owner_task->tid = 2002;
    current = owner_task;
    ext4_build_status status;
    assert(build(status) == -EIO && live_allocations.size() == 8 && !requests());
    ext4fs_quiescent_exit();
    delete owner_task;
}

static void start_window()
{
    BlockAccessToken parent = 0;
    assert(block_access_claim(extent(0), true, &parent) == 0);
    window = {&nodes[0], extent(0), parent, MiB, 32 * MiB};
    use_window = true;
}

static void parent_still_owned()
{
    assert(block_access_validate_owned_exclusive(window.lease, extent(0), MiB, 32 * MiB) == 0);
    BlockAccessToken other;
    for (unsigned id : {0U, 1U, 2U, 3U, 4U})
        assert(block_access_claim(extent(id), false, &other) == -EBUSY);
    unsigned active = 0;
    for (const Access &entry : leases) active += bool(entry.token);
    assert(active == 1); // The child never claims an overlapping sublease.
}

static void successful_window()
{
    start_window();
    successful_build(false);
    parent_still_owned();
    // Whole-disk backend storage outside the chosen partition remains exact,
    // including GPT areas and sibling space, not merely its boundary bytes.
    assert(std::all_of(storage.begin(), storage.begin() + MiB, [](uint8_t b) { return b == 0xa5; }));
    assert(std::all_of(storage.begin() + 33 * MiB, storage.end(), [](uint8_t b) { return b == 0xa5; }));
    // Descriptor/status overlap is supported through a real input snapshot.
    union { BlockAccessWindow window; ext4_build_status status; } overlap;
    overlap.window = window;
    auto opts = options();
    assert(ext4fs_build_window(&overlap.window, &opts, input.data(), input.size(), &overlap.status) == 0);
    assert(overlap.status.import_complete && overlap.status.format.bytes == 32 * MiB);
    assert_clean();
    parent_still_owned();
    inspect_tree();
    assert(block_access_release(window.lease) == 0);
    assert_claimable(0);
}

static void rejected_window()
{
    start_window();
    const BlockAccessWindow original = window;
    auto expect = [&](int result)
    {
        ext4_build_status status;
        unsigned before = requests();
        assert(build(status) == result && requests() == before);
        assert_clean();
    };
    window.node = &nodes[1]; expect(-ENODEV); window = original;
    ++window.whole.physical_generation; expect(-ENODEV); window = original;
    ++window.whole.generation; expect(-ENODEV); window = original;
    ++window.whole.bytes; expect(-ENODEV); window = original;
    window.lease = 0; expect(-EINVAL); window = original;
    window.lease += 100000; expect(-EINVAL); window = original;
    window.offset = 1; expect(-EINVAL); window = original;
    window.offset = UINT64_MAX; expect(-EINVAL); window = original;
    window.offset = 95 * MiB; expect(-EINVAL); window = original;
    window.bytes = 0; expect(-EINVAL); window = original;
    window.bytes = 32 * MiB + 1; expect(-EINVAL); window = original;
    window.bytes = 31 * MiB; expect(-EINVAL); window = original;
    ++nodes[0].size; expect(-EINVAL); --nodes[0].size;
    ++handles[0].generation; expect(-ENODEV); --handles[0].generation;
    device_ctl[0].sector_size = 4096; expect(-EOPNOTSUPP); device_ctl[0].sector_size = 512;
    device_ctl[0].vdiskid = 9; expect(-ENODEV); device_ctl[0].vdiskid = 0;
    ++device_ctl[0].size; expect(-ENODEV); --device_ctl[0].size;
    current = &reaper; expect(-EPERM); current = &caller;
    ++caller.tid; expect(-EPERM); --caller.tid;
    deny_access = true; expect(-EACCES); deny_access = false;
    scheduler_enabled = false; expect(-EWOULDBLOCK); scheduler_enabled = true;
    interrupts_enabled = false; expect(-EWOULDBLOCK); interrupts_enabled = true;
    input.back() ^= 1; expect(-EINVAL); input.back() ^= 1;
    auto opts = options();
    ext4_build_status status;
    assert(ext4fs_build_window(nullptr, &opts, input.data(), input.size(), &status) == -EINVAL);
    auto copy = input;
    assert(ext4fs_build_window(&window, &opts, input.data(), input.size(),
                               reinterpret_cast<ext4_build_status *>(input.data())) == -EINVAL);
    assert(input == copy && !requests());
    parent_still_owned();
    assert(block_access_release(window.lease) == 0);
    assert_claimable(0);
}

static void allocated_window()
{
    start_window();
    ext4_build_status status;
    for (unsigned slot = 1; slot <= 8; ++slot)
    {
        allocations = 0;
        fail_allocation = slot;
        assert(build(status) == -ENOMEM && !requests());
        assert_clean();
        parent_still_owned();
    }
    fail_allocation = 0;
    nodes[0].refcount = uint32_t(-1);
    assert(build(status) == -EOVERFLOW && !requests());
    nodes[0].refcount = 1;
    assert_clean();
    parent_still_owned();
    assert(block_access_release(window.lease) == 0);
}

static void quarantined_window(const std::string &mode)
{
    start_window();
    if (mode == "window_format_io") fail_flush = 1;
    if (mode == "window_import_read") fail_read = true;
    if (mode == "window_import_flush") fail_flush = 6;
    ext4_build_status status;
    assert(build(status) == -EIO && status.quarantined && status.format.io_failed);
    auto *context = reinterpret_cast<BuildContext *>(format_contexts);
    assert(context && !context->format.owns_lease && context->format.lease == window.lease);
    assert(context->storage.data && live_allocations.count(context->storage.data));
    assert(nodes[0].refcount == 2 && live_allocations.size() == 8 && !closes);
    unsigned before = requests();
    assert(block_access_release(window.lease) == -EIO);
    assert(build(status) == -EIO && requests() == before && live_allocations.size() == 8);
    for (unsigned id : {0U, 1U, 2U, 3U, 4U})
    {
        BlockAccessToken token;
        assert(block_access_claim(extent(id), false, &token) == -EIO);
    }
}

static void callback_window(const std::string &mode)
{
    start_window();
    Guard guard;
    auto *context = static_cast<FormatContext *>(observe_calloc(1, sizeof(FormatContext)));
    context->device = window.node;
    context->extent = window.whole;
    context->lease = window.lease;
    context->io_offset = window.offset;
    context->io_bytes = window.bytes;
    context->workspace = static_cast<xjext4::FormatWorkspace *>(observe_malloc(sizeof(xjext4::FormatWorkspace)));
    context->geometry.blocks = window.bytes / 4096;
    ++nodes[0].refcount;
    format_contexts = context;
    uint8_t data[2] = {};
    assert(format_read(context, 0, data, 1) && data[0] == 0xa5);
    assert(format_write(context, window.bytes - 1, data, 1));
    assert(format_flush(context)); // A genuine whole-disk flush is authorized.
    unsigned before = requests();
    if (mode == "window_read_overflow") assert(!format_read(context, UINT64_MAX, data, 1));
    if (mode == "window_write_overrun") assert(!format_write(context, window.bytes - 1, data, 2));
    if (mode == "window_descriptor_overflow")
    {
        context->io_offset = UINT64_MAX;
        assert(!format_flush(context));
    }
    if (mode == "window_wrong_owner")
    {
        current = &reaper;
        assert(!format_flush(context));
        current = &caller;
    }
    if (mode == "window_reused_tid")
    {
        ++caller.tid;
        assert(!format_read(context, 0, data, 1));
        --caller.tid;
    }
    if (mode == "window_stale_node")
    {
        ++handles[0].generation;
        assert(!format_write(context, 0, data, 1));
        --handles[0].generation;
    }
    if (mode == "window_changed_sector")
    {
        device_ctl[0].sector_size = 4096;
        assert(!format_flush(context));
        device_ctl[0].sector_size = 512;
    }
    if (mode == "window_poisoned")
    {
        block_access_poison(window.lease);
        assert(!format_read(context, 0, data, 1));
    }
    assert(context->io_failed && requests() == before && !closes);
    assert(!format_read(context, 0, data, 1) && !format_write(context, 0, data, 1) && !format_flush(context));
    assert(block_access_release(window.lease) == -EIO && requests() == before);
}

static void abandoned_window(const std::string &mode)
{
    auto *owner_task = new thread_control_block;
    owner_task->tid = 3001;
    abandon_backend = mode == "window_abandon_live_ticket" ? 2 : 1;
    std::thread owner_thread([&]()
    {
        current = owner_task;
        start_window();
        ext4_build_status status;
        (void)build(status);
        std::abort();
    });
    owner_thread.join();
    current = &reaper;
    owner_task->status = DEATH;
    block_access_abandon_owner(owner_task, owner_task->tid);
    ext4fs_quiescent_exit();
    auto *context = reinterpret_cast<BuildContext *>(format_contexts);
    assert(operation_has_failed() && context && context->format.io_failed && !context->format.owns_lease);
    assert(context->format.lease == window.lease && nodes[0].refcount == 2);
    assert(live_allocations.size() == 8 && !requests() && !closes);
    assert(block_access_release(window.lease) == -EIO);
    owner_task->~thread_control_block();
    new (owner_task) thread_control_block;
    owner_task->tid = 3002;
    current = owner_task;
    ext4_build_status status;
    assert(build(status) == -EIO && !requests() && live_allocations.size() == 8);
    assert(block_access_validate_owned_exclusive(window.lease, window.whole, window.offset, window.bytes) == -EIO);
    ext4fs_quiescent_exit();
    delete owner_task;
}

int main(int argc, char **argv)
{
    assert(argc == 3 || argc == 4);
    std::ifstream stream(argv[2], std::ios::binary);
    input.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    assert(!input.empty());
    std::string mode = argv[1];
    initial(mode != "unknown_flush" && mode != "window_unknown_flush");
    if (mode.find("stream") != std::string::npos)
    {
        assert(argc == 4);
        std::ifstream data(argv[3], std::ios::binary);
        source_data.assign(std::istreambuf_iterator<char>(data), std::istreambuf_iterator<char>());
        source_reader = {source_read, nullptr, source_data.size()};
        if (mode.rfind("window_", 0) == 0) start_window();
        if (mode.find("fault") != std::string::npos)
        {
            source_fail_at = 1;
            ext4_build_status status;
            assert(build(status) == -EIO && source_failed && status.quarantined && status.import_io_failed);
            assert(source_failure_requests == requests() && format_contexts && live_allocations.size() == 8);
            const unsigned before = requests();
            assert(build(status) == -EIO && requests() == before && source_calls == 1);
        }
        else if (use_window)
        {
            successful_build(false); parent_still_owned();
            assert(block_access_release(window.lease) == 0);
        }
        else successful_build();
        assert(source_calls && source_calls <= 2);
    }
    else if (mode == "success") successful_build();
    else if (mode == "reject") reject_build();
    else if (mode == "allocation") allocation_build();
    else if (mode == "conflicts") conflict_build();
    else if (mode == "budget" || mode == "unknown_flush")
    {
        ext4_build_status status;
        assert(build(status) == (mode == "budget" ? -ENOSPC : -EOPNOTSUPP) && !requests());
        assert_clean();
        assert_claimable(1);
    }
    else if (mode == "format_io" || mode == "import_read" || mode == "import_flush") quarantined_build(mode);
    else if (mode == "abandon_before_ticket" || mode == "abandon_live_ticket") abandoned_build(mode);
    else if (mode == "window_success") successful_window();
    else if (mode == "window_reject") rejected_window();
    else if (mode == "window_allocation") allocated_window();
    else if (mode == "window_budget" || mode == "window_unknown_flush")
    {
        start_window();
        ext4_build_status status;
        assert(build(status) == (mode == "window_budget" ? -ENOSPC : -EOPNOTSUPP) && !requests());
        assert_clean();
        parent_still_owned();
        assert(block_access_release(window.lease) == 0);
    }
    else if (mode == "window_format_io" || mode == "window_import_read" || mode == "window_import_flush")
        quarantined_window(mode);
    else if (mode == "window_abandon_before_ticket" || mode == "window_abandon_live_ticket") abandoned_window(mode);
    else if (mode.rfind("window_", 0) == 0) callback_window(mode);
    else std::abort();
    std::printf("PASS actual build adapter: %s\n", mode.c_str());
    return 0;
}
