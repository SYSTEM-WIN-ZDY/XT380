// SPDX-License-Identifier: Apache-2.0
// Actual registry/devfs/source code; only CPU, hardware-match and VFS callbacks
// are seams. Every effect asserts that neither registry nor tree spin is held.
#include <installer/source_lifetime.h>
#include <installer/source_reader.h>
#include <task/pcb.h>
#include <cassert>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Actual boot idle is assigned the initial now_tid value zero.
static Task boot{0, RUNNING}, worker{2, RUNNING};
static tcb_t current = &boot;
tcb_t get_current_task() { return current; }
bool scheduler_task_referenced(tcb_t) { return false; }
static unsigned host_lock_depth, tree_depth, backend_io, match_calls, closes;
#include "registry.inc"

static device_t device_ctl[256];
static unsigned devfs_id = 5;
static vfs_node root, node, duplicate, children[4100];
static list links[4100];
static vfs_node_t devfs_root = &root;
static bool retiring, close_fails, post_release_poison;
static int match_failure_call, match_error = -ESTALE;
static void assert_unlocked() { assert(!host_lock_depth && !tree_depth); }
static void vfs_child_lock() { assert(!tree_depth); ++tree_depth; }
static void vfs_child_unlock() { assert(tree_depth == 1); --tree_depth; }
static bool vfs_node_retiring_locked(vfs_node_t value)
{
    assert(tree_depth == 1);
    return retiring && value == &node;
}
void empty() {}
static size_t write_backend(int, uint8_t *, size_t, size_t) { ++backend_io; assert(false); return 0; }
static vfs_node_t vfs_open(const char *) { assert_unlocked(); ++root.refcount; return &root; }
static vfs_node_t vfs_child_append(vfs_node_t parent, const char *, void *handle)
{
    assert_unlocked();
    assert(!parent->child);
    node = {};
    node.type = file_none;
    node.parent = parent;
    node.refcount = 1;
    node.handle = handle;
    links[0] = {&node, nullptr, nullptr};
    parent->child = &links[0];
    return &node;
}
void llist_append(llist_header *, llist_header *) { assert(tree_depth == 1); }
int vfs_close(vfs_node_t value)
{
    assert_unlocked();
    ++closes;
    if (close_fails) return -EIO;
    assert(value && value->refcount > 1);
    --value->refcount;
    if (post_release_poison)
    {
        post_release_poison = false;
        block_access_abandon_owner(&boot, boot.tid);
    }
    return 0;
}
constexpr int EOK = 0;
#include "devfs.inc"

static RegisteredDeviceHandle registered, second_registered;
static uint64_t whole_generation;
static uint64_t source_bytes = 64ULL << 20;
static uint32_t sector_bytes = 512;
static bool source_read_fault;
static bool usb_guard = true;
static bool usb_disconnect_during_read;
static bool allow_boot_read;

int block_source_require_usb_guard(const XJ_INSTALLER_SOURCE &, const BlockExtent &)
{
    assert_unlocked();
    return usb_guard ? 0 : -EOPNOTSUPP;
}

size_t vfs_read(vfs_node_t selected, void *output, uint64_t offset, size_t bytes)
{
    assert_unlocked();
    assert(selected == &node && current->ime_storage_depth == 1);
    assert(current == &worker || (allow_boot_read && current == &boot && current->task_level == TASK_IDLE_LEVEL));
    assert(bytes <= 65536 && !(offset % sector_bytes) && !(bytes % sector_bytes));
    BlockAccessToken ticket = 0;
    assert(block_access_io_begin(1, whole_generation, offset, bytes, &ticket) == 0);
    ++backend_io;
    auto *data = static_cast<uint8_t *>(output);
    for (size_t i = 0; i < bytes; ++i) data[i] = uint8_t(((offset + i) / 512) ^ (offset + i));
    block_access_io_end(ticket);
    if (usb_disconnect_during_read) usb_guard = false;
    return source_read_fault ? bytes - 1 : bytes;
}

int block_source_match(const XJ_INSTALLER_SOURCE &, BlockExtent *output)
{
    assert_unlocked();
    if (int(++match_calls) == match_failure_call) return match_error;
    return block_access_resolve(1, whole_generation, output);
}

static XJ_INSTALLER_SOURCE source_identity()
{
    XJ_INSTALLER_SOURCE source = {};
    source.physical_block_size = sector_bytes;
    source.physical_bytes = source_bytes;
    return source;
}

static void setup()
{
    assert(block_access_register_whole(1, source_bytes, true) == 0);
    whole_generation = block_access_generation(1);
    assert(block_access_publish_device(1, whole_generation) == 0);
    device_ctl[1] = {1, DEVICE_BLOCK, source_bytes, sector_bytes, 1, write_backend, "arbitrary-label"};
    root = {devfs_id, file_dir, 1, nullptr, 0, 0, 0, nullptr, nullptr};
    registered.handle.device = &device_ctl[1];
    registered.generation = whole_generation;
    node = {devfs_id, file_block, 1, &registered.handle, source_bytes, sector_bytes, 1, &root, nullptr};
    links[0] = {&node, nullptr, nullptr};
    root.child = &links[0];
}

static void assert_idle()
{
    assert_unlocked();
    assert(!backend_io);
    assert(block_access_unregister(1) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *scenario = argv[1];
    bool streaming = !std::strcmp(scenario, "readonly_stream") ||
                     !std::strcmp(scenario, "readonly_source_fault") || !std::strcmp(scenario, "stream_writable") ||
                     !std::strncmp(scenario, "usb_", 4) || !std::strcmp(scenario, "boot_owner_stream");
    if (!std::strcmp(scenario, "optical")) sector_bytes = 2048;
    if (streaming) sector_bytes = 2048;
    setup();
    installer::SourceLifetime source = {};
    auto input = source_identity();
    if (streaming)
    {
        input.flags = XJ_INSTALLER_SOURCE_READ_ONLY;
        if (!std::strncmp(scenario, "usb_", 4))
        {
            input.transport = XJ_INSTALLER_SOURCE_USB;
            input.flags = 0;
            usb_guard = std::strcmp(scenario, "usb_unguarded");
        }
        if (std::strcmp(scenario, "stream_writable")) device_ctl[1].write = nullptr;
        int result = installer::retain_source(input, &source, true);
        if (!std::strcmp(scenario, "usb_unguarded"))
        {
            assert(result == -EOPNOTSUPP && !source.lease && !backend_io);
            assert_idle();
            return 0;
        }
        if (!std::strcmp(scenario, "stream_writable"))
        {
            assert(result == -ESTALE && !backend_io && !source.lease);
            assert_idle();
            return 0;
        }
        assert(!result && !source.reference.writable && source.read_only_stream);
        if (!std::strcmp(scenario, "boot_owner_stream"))
        {
            installer::SourceReadContext reader;
            reader.source = &source;
            uint8_t data[512];
            current->task_level = TASK_IDLE_LEVEL;
            assert(installer::read_source_device(&reader, 0, data, sizeof(data)) == -EPERM && !backend_io);
            reader.preparing = true;
            allow_boot_read = true;
            assert(!installer::read_source_device(&reader, 0, data, sizeof(data)) && backend_io == 1);
            allow_boot_read = false;
            ++current->tid;
            assert(installer::read_source_device(&reader, 0, data, sizeof(data)) == -EPERM && backend_io == 1);
            --current->tid;
            current = &worker;
            current->task_level = TASK_IDLE_LEVEL;
            assert(installer::read_source_device(&reader, 0, data, sizeof(data)) == -EPERM && backend_io == 1);
            current = &boot;
            current->task_level = TASK_USER_LEVEL;
            assert(installer::read_source_device(&reader, 0, data, sizeof(data)) == -EPERM && backend_io == 1);
            current->task_level = TASK_IDLE_LEVEL;
            reader.preparing = false;
            assert(installer::read_source_device(&reader, 0, data, sizeof(data)) == -EPERM && backend_io == 1);
            assert(!reader.busy && current->ime_storage_depth == 0);
            return 0;
        }
        assert(installer::publish_source(&source) == 0);
        if (!std::strcmp(scenario, "usb_disconnected"))
        {
            usb_guard = false;
            assert(installer::validate_source(source) == -EOPNOTSUPP);
            assert(!backend_io);
            return 0;
        }
        assert(block_access_unregister(1) == -EBUSY);
        uint64_t extents[] = {0, 4096, 4096, 4096, 16384, 4096};
        xjinstaller::StreamIndex index;
        index.data_bytes = 8192; index.extent_count = 2;
        index.extents = {reinterpret_cast<const uint8_t *>(extents), sizeof(extents)};
        installer::SourceReadContext reader;
        reader.source = &source; reader.index = &index;
        current = &worker;
        uint8_t data[4096];
        source_read_fault = !std::strcmp(scenario, "readonly_source_fault");
        usb_disconnect_during_read = !std::strcmp(scenario, "usb_midread_disconnect");
        if (usb_disconnect_during_read) std::memset(data, 0x5a, sizeof(data));
        result = installer::read_stream_source(&reader, 3072, data, sizeof(data));
        assert(!reader.busy && current->ime_storage_depth == 0);
        if (source_read_fault || usb_disconnect_during_read)
        {
            assert(result == (source_read_fault ? -EIO : -EOPNOTSUPP) && backend_io == 1);
            if (usb_disconnect_during_read) assert(data[0] == 0x5a);
            assert(installer::read_stream_source(&reader, 0, data, 1) == -EIO && backend_io == 1);
            assert(installer::validate_source(source) == -EIO);
        }
        else
        {
            assert(!result && backend_io == 2);
            for (size_t i = 0; i < sizeof(data); ++i)
            {
                uint64_t logical = 3072 + i, physical = logical < 4096 ? logical + 4096 : logical - 4096 + 16384;
                assert(data[i] == uint8_t((physical / 512) ^ physical));
            }
            assert(installer::read_stream_source(&reader, 8192, data, 1) == -EINVAL && backend_io == 2);
            current->task_level = TASK_USER_LEVEL;
            assert(installer::read_stream_source(&reader, 0, data, 1) == -EPERM && backend_io == 2);
        }
        return 0;
    }
    int expected = 0;
    BlockAccessToken existing = 0;
    bool management_busy = !std::strcmp(scenario, "management_busy");
    if (management_busy)
    {
        current = &worker;
        assert(block_access_management_begin(&existing) == 0);
        current = &boot;
        expected = -EBUSY;
    }
    if (!std::strcmp(scenario, "existing_shared") || !std::strcmp(scenario, "existing_exclusive"))
    {
        BlockExtent extent;
        assert(block_access_resolve(1, whole_generation, &extent) == 0);
        current = &worker;
        assert(block_access_claim(extent, !std::strcmp(scenario, "existing_exclusive"), &existing) == 0);
        current = &boot;
        expected = -EBUSY;
    }
    if (!std::strcmp(scenario, "no_current_task")) { current = nullptr; expected = -EPERM; }
    if (!std::strcmp(scenario, "unsupported")) { match_failure_call = 1; match_error = -EOPNOTSUPP; expected = -EOPNOTSUPP; }
    if (!std::strcmp(scenario, "missing_node")) { root.child = nullptr; expected = -ENODEV; }
    if (!std::strcmp(scenario, "duplicate_node"))
    {
        duplicate = node;
        links[1] = {&duplicate, nullptr, &links[0]};
        links[0].next = &links[1];
        expected = -EEXIST;
    }
    if (!std::strcmp(scenario, "stale_node")) { ++registered.generation; expected = -ENODEV; }
    if (!std::strcmp(scenario, "overflow_ref")) { node.refcount = UINT32_MAX; expected = -EOVERFLOW; }
    if (!std::strcmp(scenario, "retiring_node")) { retiring = true; expected = -ENODEV; }
    if (!std::strcmp(scenario, "deep_tree"))
    {
        root.child = &links[0];
        for (unsigned i = 0; i < 35; ++i)
        {
            children[i] = {devfs_id, file_dir, 1, nullptr, 0, 0, 0, nullptr, i < 34 ? &links[i + 1] : nullptr};
            links[i] = {&children[i], nullptr, nullptr};
        }
        expected = -E2BIG;
    }
    if (!std::strcmp(scenario, "wide_tree"))
    {
        for (unsigned i = 0; i < 4097; ++i)
        {
            children[i] = {devfs_id, file_dir, 1, nullptr, 0, 0, 0, &root, nullptr};
            links[i] = {&children[i], i < 4096 ? &links[i + 1] : nullptr, i ? &links[i - 1] : nullptr};
        }
        expected = -E2BIG;
    }
    if (!std::strcmp(scenario, "geometry")) { node.realsize *= 2; expected = -ESTALE; }
    if (!std::strcmp(scenario, "metadata")) { --device_ctl[1].size; expected = -ESTALE; }
    if (!std::strcmp(scenario, "postmatch") || !std::strcmp(scenario, "postmatch_close_error"))
    {
        match_failure_call = 2;
        expected = -ESTALE;
        if (!std::strcmp(scenario, "postmatch_close_error")) { close_fails = true; expected = -EIO; }
    }
    if (!std::strcmp(scenario, "pin_cleanup_error"))
    {
        node.realsize *= 2;
        close_fails = true;
        expected = -EIO;
    }
    if (!std::strcmp(scenario, "registration") || !std::strcmp(scenario, "registration_stream"))
    {
        bool stream = !std::strcmp(scenario, "registration_stream");
        if (stream) device_ctl[1].type = DEVICE_STREAM;
        root.child = nullptr;
        root.handle = &second_registered.handle;
        second_registered.handle.is_dir = true;
        assert(devfs_register0(nullptr, 1) == 0);
        if (stream)
        {
            assert(node.type == file_none && !node.size && !node.realsize && !node.rdev);
            expected = -ESTALE;
        }
        else assert(node.type == file_block && node.fsid == devfs_id && node.size == source_bytes &&
                    node.realsize == sector_bytes && node.rdev == 1);
    }
    int result = installer::retain_source(input, &source);
    assert(result == expected);
    if (expected)
    {
        assert(!backend_io);
        if (close_fails)
        {
            assert(source.reference.node && source.lease && installer::validate_source(source) == -EIO);
            assert(block_access_unregister(1) == -EIO);
        }
        else
        {
            assert(!source.reference.node && !source.lease);
            if (existing)
            {
                current = &worker;
                if (management_busy) block_access_management_end(existing);
                else assert(block_access_release(existing) == 0);
                current = &boot;
            }
            assert_idle();
        }
        return 0;
    }
    assert(source.reference.node == &node && node.refcount == 2);
    assert(block_access_unregister(1) == -EBUSY);
    assert(installer::validate_source(source) == 0);
    current = &worker;
    assert(installer::validate_source(source) == 0);
    BlockAccessToken ticket = 0;
    assert(block_access_io_begin(1, whole_generation, 0, sector_bytes, &ticket) == -EBUSY && !ticket);
    assert(block_access_release(source.lease) == -EPERM);
    assert(installer::release_source_boot_only(&source) == -EPERM);
    if (!std::strcmp(scenario, "other_owner"))
    {
        assert(installer::publish_source(&source) == -EPERM);
        current = &boot;
        assert(installer::release_source_boot_only(&source) == 0);
        assert_idle();
        return 0;
    }
    current = &boot;
    if (!std::strcmp(scenario, "reentrant")) assert(installer::retain_source(input, &source) == -EBUSY);
    if (!std::strcmp(scenario, "owner_death"))
    {
        boot.status = DEATH;
        current = &worker;
        assert(installer::validate_source(source) == -EIO);
        assert(!backend_io);
        return 0;
    }
    if (!std::strcmp(scenario, "owner_reuse"))
    {
        block_access_abandon_owner(&boot, boot.tid);
        ++boot.tid;
        assert(installer::validate_source(source) == -EIO);
        assert(!backend_io);
        return 0;
    }
    if (!std::strcmp(scenario, "generation"))
    {
        ++whole_generation;
        assert(installer::validate_source(source) == -ENODEV);
        --whole_generation;
    }
    if (!std::strcmp(scenario, "foreign_token"))
    {
        BlockExtent foreign;
        assert(block_access_register_whole(3, source_bytes, true) == 0);
        assert(block_access_publish_device(3, block_access_generation(3)) == 0);
        assert(block_access_resolve(3, 0, &foreign) == 0);
        assert(block_access_validate_retained_exclusive(source.lease, foreign) == -EINVAL);
    }
    if (!std::strcmp(scenario, "published"))
    {
        assert(installer::publish_source(&source) == 0);
        assert(installer::publish_source(&source) == -EBUSY);
        assert(installer::release_source_boot_only(&source) == -EPERM);
        current = &worker;
        assert(installer::source_node(source) == &node);
        assert(!backend_io);
        return 0;
    }
    if (!std::strcmp(scenario, "quarantine"))
    {
        assert(installer::publish_source(&source) == 0);
        installer::quarantine_source(&source);
        assert(installer::validate_source(source) == -EIO);
        assert(installer::release_source_boot_only(&source) == -EPERM);
        assert(block_access_unregister(1) == -EIO);
        assert(node.refcount == 2 && !backend_io);
        return 0;
    }
    if (!std::strcmp(scenario, "rollback_close_error")) close_fails = true;
    if (!std::strcmp(scenario, "rollback_release_error")) post_release_poison = true;
    result = installer::release_source_boot_only(&source);
    if (close_fails || !std::strcmp(scenario, "rollback_release_error"))
    {
        assert(result == -EIO && installer::validate_source(source) == -EIO && source.lease);
        assert(block_access_unregister(1) == -EIO);
        return 0;
    }
    assert(result == 0 && node.refcount == 1);
    if (!std::strcmp(scenario, "shared_lease") || !std::strcmp(scenario, "scan_lease"))
    {
        BlockExtent extent;
        assert(block_access_resolve(1, whole_generation, &extent) == 0);
        BlockAccessToken invalid = 0;
        if (!std::strcmp(scenario, "shared_lease")) assert(block_access_claim(extent, false, &invalid) == 0);
        else assert(block_access_scan_begin(1, &invalid) == 0);
        assert(block_access_validate_retained_exclusive(invalid, extent) == -EPERM);
        assert(block_access_release(invalid) == 0);
    }
    assert_idle();
}
