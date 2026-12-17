// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include "root_binding.h"
#include "../OpenXJ380/include/block_access.h"
#include "../OpenXJ380/driver/fs/ext4/format.h"

using errno_t = int;
struct list { void *data; list *prev, *next; };
using list_t = list *;
struct llist_header { void *next, *previous; };
#include "root_graft_api.inc"
struct spin_t { std::mutex mutex; };
static thread_local unsigned held_locks;
static spin_t vfs_child_list_lock;
static void spin_lock(spin_t *lock) { lock->mutex.lock(); ++held_locks; }
static void spin_unlock(spin_t *lock) { assert(held_locks); --held_locks; lock->mutex.unlock(); }
static void inotify_flush_readiness() { assert(!held_locks); }
static int fail_allocation = -1, live_allocations, allocation_calls;
static size_t failed_allocation_size;
static void *checked_malloc(size_t size)
{
    assert(!held_locks);
    ++allocation_calls;
    if (fail_allocation >= 0 && fail_allocation-- == 0)
    {
        failed_allocation_size = size;
        return nullptr;
    }
    void *result = std::malloc(size);
    if (result) ++live_allocations;
    return result;
}
static void *checked_calloc(size_t count, size_t size)
{
    assert(!size || count <= size_t(-1) / size);
    void *result = checked_malloc(count * size);
    if (result) memset(result, 0, count * size);
    return result;
}
static void checked_free(void *pointer)
{
    assert(!held_locks);
    if (pointer) --live_allocations;
    std::free(pointer);
}
static char *checked_strdup(const char *text)
{
    auto *copy = static_cast<char *>(checked_malloc(strlen(text) + 1));
    if (copy) strcpy(copy, text);
    return copy;
}
static list_t list_alloc(void *data)
{
    auto *node = static_cast<list_t>(checked_malloc(sizeof(list)));
    if (node) *node = {data, nullptr, nullptr};
    return node;
}
static list_t list_free_with(list_t head, void (*destroy)(void *))
{
    while (head)
    {
        list_t next = head->next;
        // Keep the real void* callback ABI; production supplies a typed shim.
        destroy(head->data);
        checked_free(head);
        head = next;
    }
    return nullptr;
}
static bool fs_readonly[256], fs_managed_lifetime[256];
static unsigned readonly_traversals[256], path_traversals;
static vfs_node_t readonly_unmounting[256], retiring_subtrees[64];
struct DetachedRetention { vfs_node_t node, mount; };
static DetachedRetention detached_retentions[64];
static bool detached_retention_overflow;
static vfs_node_t rootdir, devnode, device;
static int permission_error;
static void permissions_set_file_error(int error) { permission_error = error; }
static constexpr unsigned PAGE_SIZE = 4096;
static constexpr int VFS_STATUS_SUCCESS = 0;
static errno_t vfs_close(vfs_node_t node)
{
    assert(!held_locks && node);
    if (node != rootdir) { assert(node->refcount); --node->refcount; }
    return VFS_STATUS_SUCCESS;
}
void vfs_free(vfs_node_t);
#define unlikely(value) (value)
#define malloc checked_malloc
#define free checked_free
#define strdup checked_strdup
#include "root_graft_vfs.inc"
#undef malloc
#undef free
#undef strdup

static unsigned writer_opens, writer_closes;
static bool recovery_needed;
static int writer_open_error, writer_close_error;
namespace xjext4 {
using Size = size_t;
using Reader = bool (*)(void *, uint64_t, void *, Size);
struct Inode { uint32_t number; uint16_t mode; };
struct Performance;
struct WriteDevice
{
    Reader read;
    bool (*write)(void *, uint64_t, const void *, Size);
    bool (*flush)(void *);
    void *context;
    uint64_t bytes;
    Performance *performance;
};
struct WriteWorkspace { uint8_t bytes[4096]; };
struct WriteStorage { void *data; Size bytes; };
struct Volume
{
    int mount(Reader, void *, uint64_t) { return 0; }
    int read_inode(uint32_t number, Inode &inode) const { inode = {number, 0040000}; return 0; }
};
struct WriteSession
{
    using InitialValidator = int (*)(void *, const Volume &);
    Volume volume;
    static int storage_size(const WriteDevice &, Size &bytes) { bytes = 4096; return 0; }
    int open(const WriteDevice &, WriteWorkspace &, InitialValidator validator, void *context,
             const WriteStorage *storage)
    {
        assert(!held_locks && storage && storage->data && storage->bytes == 4096);
        ++writer_opens;
        if (writer_open_error) return writer_open_error;
        if (validator) { int error = validator(context, volume); if (error) return error; }
        recovery_needed = true;
        return 0;
    }
    const Volume &view() const { return volume; }
    void enable_large_writes() { assert(recovery_needed && !held_locks); }
    int close()
    {
        assert(!held_locks);
        ++writer_closes;
        if (writer_close_error) return writer_close_error;
        recovery_needed = false;
        return 0;
    }
};
}
// This fixture replaces backend reads, so no physical cache frames are acquired.
struct LargeReadCache { void release() {} };
#include "root_graft_adapter_types.inc"
static int prune_shared_files(Mount *mount)
{
    assert(!held_locks && !mount->shared_files);
    return 0;
}
static Mount *mounts[16];
static Mount *quarantined_mounts;
static bool lease_held;
static unsigned lease_poisons;
int block_access_resolve_node(vfs_node_t node, BlockExtent *extent)
{
    assert(!held_locks);
    *extent = {0, 0, 1, 1, 0, node->size};
    return 0;
}
int block_access_claim(const BlockExtent &, bool exclusive, BlockAccessToken *token)
{
    assert(!held_locks && !exclusive && !lease_held);
    *token = 1;
    lease_held = true;
    return 0;
}
int block_access_require_flush(const BlockExtent &) { return 0; }
int block_access_release(BlockAccessToken token)
{
    assert(!held_locks && token == 1 && lease_held);
    lease_held = false;
    return 0;
}
void block_access_poison(BlockAccessToken token)
{
    assert(!held_locks && token == 1 && lease_held);
    ++lease_poisons;
}
static int filesystem_id = 1, readonly_id = 2;
static bool operations_finished;
struct MountTask { unsigned ime_storage_depth; };
static MountTask mount_task;
static MountTask *get_current_task() { return &mount_task; }
using tcb_t = MountTask *;
static unsigned native_guard_depth;
struct Guard
{
    Guard() { assert(!held_locks); ++native_guard_depth; }
    ~Guard() { assert(native_guard_depth); --native_guard_depth; }
};
static bool operation_has_failed() { return false; }
static int failure(int error) { if (error < 0) permissions_set_file_error(-error); return error; }
static bool is_virtual_fs(const char *source) { return uintptr_t(source) < 4096; }
static vfs_node_t vfs_open(const char *)
{
    assert(!held_locks && !native_guard_depth && mount_task.ime_storage_depth == 1);
    ++device->refcount;
    return device;
}
static bool read_device(void *, uint64_t, void *, size_t) { return true; }
static bool write_device(void *, uint64_t, const void *, size_t) { return true; }
static bool flush_device(void *) { return true; }
static void write_serial_fmt(const char *, ...) { assert(!held_locks); }
static void close_previous(void *) { assert(false); }
static vfs_callback previous_callbacks;
static vfs_filesystem previous_filesystem;
static vfs_filesystem_t get_filesystem_node(vfs_node_t) { return &previous_filesystem; }
static int vfs_publish_readonly_mount(vfs_node_t, const vfs_node *) { assert(false); return -EINVAL; }
struct RootValidation { const XJ_ROOT_BINDING *binding; uint8_t buffer[4096]; bool kernel_on_esp = false; };
static int validate_bound_root(void *context, const xjext4::Volume &)
{
    assert(xj_root_binding_valid(static_cast<RootValidation *>(context)->binding));
    return 0;
}
static Node *attach(Mount *, const xjext4::Inode &);
static bool fail_first_private_child;
static int update(Node *handle, vfs_node_t node)
{
    // Backend enumeration is replaced; allocation, actual mount rollback and
    // actual VFS publication/freeing execute unchanged below.
    node->type = file_dir;
    node->inode = 2;
    node->visited = true;
    handle->node = node;
    static const char *names[] = {"dev", "system", "config"};
    if (fail_first_private_child) fail_allocation = 0;
    for (unsigned i = 0; i < 3; ++i)
    {
        vfs_node_t child = vfs_node_alloc(nullptr, names[i]);
        if (!child) return -ENOMEM;
        child->type = file_dir;
        child->root = node->root;
        child->fsid = 1;
        child->handle = attach(handle->mount, {i + 3, 0040000});
        list_t entry = child->handle ? list_alloc(child) : nullptr;
        if (!entry)
        {
            vfs_free(child);
            return -ENOMEM;
        }
        entry->next = node->child;
        if (entry->next) entry->next->prev = entry;
        node->child = entry;
    }
    return 0;
}
#define malloc checked_malloc
#define calloc checked_calloc
#define free checked_free
#include "root_graft_adapter.inc"
#undef malloc
#undef calloc
#undef free

static XJ_ROOT_BINDING binding;
static void set32(uint8_t *bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) bytes[i] = uint8_t(value >> (8 * i));
}
static void fixture()
{
    assert(!rootdir && !live_allocations);
    rootdir = vfs_node_alloc(nullptr, "/");
    rootdir->type = file_dir;
    rootdir->refcount = 11; // Includes pre-boot cwd/aliases; root identity stays fixed.
    devnode = vfs_node_alloc(rootdir, "dev");
    devnode->type = file_dir;
    devnode->fsid = 3;
    devnode->is_mount = true;
    device = vfs_node_alloc(devnode, "nvme0p0");
    device->type = file_block;
    device->refcount = 7;
    device->size = 16 * 1024 * 1024;
    memset(&binding, 0, sizeof(binding));
    memcpy(binding.bytes, "XJROOT01", 8);
    set32(binding.bytes + 8, 1);
    set32(binding.bytes + 12, 96);
    set32(binding.bytes + 80, 12345);
    set32(binding.bytes + 92, xj_root_binding_crc32c(binding.bytes, 92));
    fs_managed_lifetime[1] = true;
    writer_opens = writer_closes = 0;
    writer_open_error = writer_close_error = 0;
    recovery_needed = false;
    previous_callbacks.close = close_previous;
    previous_filesystem.callback = &previous_callbacks;
}
static void drop_fixture_reference_markers(vfs_node_t node)
{
    // The 11/7 counts in this fixture are identity sentinels, not live FDs.
    // Their preservation was asserted above; dispose the private fixture only
    // after explicitly releasing those synthetic references.
    node->refcount = 1;
    for (list_t entry = node->child; entry; entry = entry->next)
        drop_fixture_reference_markers(static_cast<vfs_node_t>(entry->data));
}

static void cleanup()
{
    fail_allocation = -1;
    writer_close_error = 0;
    drop_fixture_reference_markers(rootdir);
    vfs_free(rootdir);
    rootdir = nullptr;
    for (Mount *&mount : mounts) if (mount) { destroy(mount); mount = nullptr; }
    assert(!live_allocations && !held_locks && !lease_held && !quarantined_mounts);
}
static vfs_node prepared_root()
{
    vfs_node prepared = *rootdir;
    prepared.fsid = 1;
    prepared.handle = &binding;
    prepared.child = nullptr;
    prepared.inode = 2;
    for (const char *name : {"dev", "system", "config"})
    {
        auto *child = vfs_node_alloc(&prepared, name);
        assert(child);
        child->type = file_dir;
        child->parent = rootdir;
    }
    return prepared;
}
static void publication_identity_and_covered_node()
{
    fixture();
    vfs_node_t cwd = rootdir, block_alias = device;
    char *name = rootdir->name;
    auto prepared = prepared_root();
    int before = allocation_calls;
    list_t covered = nullptr;
    assert(vfs_publish_system_root(&prepared, &covered) == 0);
    assert(allocation_calls == before && rootdir == cwd && rootdir->name == name && rootdir->refcount == 11);
    assert(rootdir->is_mount && rootdir->fsid == 1 && rootdir->root == rootdir && !prepared.child);
    assert(block_alias == device && device->parent == devnode && device->refcount == 7);
    unsigned devs = 0;
    for (list_t entry = rootdir->child; entry; entry = entry->next)
    {
        auto *child = static_cast<vfs_node_t>(entry->data);
        assert(child->parent == rootdir);
        if (!strcmp(child->name, "dev")) { ++devs; assert(child == devnode); }
    }
    assert(devs == 1 && covered && !covered->next);
    assert(!strcmp(static_cast<vfs_node_t>(covered->data)->name, "dev"));
    assert(!static_cast<vfs_node_t>(covered->data)->parent);
    vfs_free(static_cast<vfs_node_t>(covered->data));
    checked_free(covered);
    cleanup();
}
static void publication_rejects_without_mutation()
{
    for (unsigned scenario = 0; scenario < 12; ++scenario)
    {
        fixture();
        auto prepared = prepared_root();
        auto *fresh = static_cast<vfs_node_t>(prepared.child->data);
        auto *placeholder = static_cast<vfs_node_t>(prepared.child->next->next->data);
        if (scenario == 0) prepared.type = file_block;
        if (scenario == 1) rootdir->type = file_block;
        if (scenario == 2) rootdir->is_mount = true;
        if (scenario == 3) rootdir->fsid = 1;
        if (scenario == 4) path_traversals = 1;
        if (scenario == 5) readonly_traversals[7] = 1;
        if (scenario == 6) placeholder->refcount = 2;
        if (scenario == 7) fresh->refcount = 2;
        if (scenario == 8) placeholder->type = file_block;
        if (scenario == 9) fresh->is_mount = true;
        if (scenario == 10) devnode->is_mount = false;
        if (scenario == 11) prepared.fsid = 2;
        vfs_node before_root = *rootdir, before_prepared = prepared, before_dev = *devnode;
        list_t covered = nullptr;
        int result = vfs_publish_system_root(&prepared, &covered);
        assert(result < 0 && !covered);
        assert(!memcmp(&before_root, rootdir, sizeof(vfs_node)));
        assert(!memcmp(&before_prepared, &prepared, sizeof(vfs_node)));
        assert(!memcmp(&before_dev, devnode, sizeof(vfs_node)));
        path_traversals = readonly_traversals[7] = 0;
        for (list_t entry = prepared.child; entry; entry = entry->next)
            drop_fixture_reference_markers(static_cast<vfs_node_t>(entry->data));
        vfs_free_child(&prepared);
        cleanup();
    }
}
static void adapter_private_oom_and_close_failure()
{
    unsigned failures = 0, cache_fallbacks = 0, cached_mounts = 0;
    for (int failure = 0; failure < 32; ++failure)
    {
        fixture();
        vfs_node previous = *rootdir;
        int baseline = live_allocations;
        failed_allocation_size = 0;
        fail_allocation = failure;
        int result = mount_volume("/dev/nvme0p0", rootdir, true, &binding);
        fail_allocation = -1;
        if (!result)
        {
            assert(rootdir->is_mount && rootdir->fsid == 1 && writer_opens == 1 && writer_closes == 0);
            assert(device->refcount == 8 && mounts[0]);
            if (failed_allocation_size)
            {
                assert(failed_allocation_size == sizeof(xjext4::MountReadCache));
                assert(!mounts[0]->read_cache);
                ++cache_fallbacks;
            }
            else
            {
                assert(mounts[0]->read_cache);
                for (uint64_t tag : mounts[0]->read_cache->tags) assert(!tag);
                assert(!mounts[0]->read_cache->tail_length);
                ++cached_mounts;
            }
            unsigned handles = 0;
            for (Node *&bucket : mounts[0]->handles)
            {
                for (Node *entry = bucket; entry; entry = entry->next)
                {
                    assert(&handle_bucket(mounts[0], entry->inode.number) == &bucket);
                    assert(entry->inode.number != 3); // Covered /dev has already left the native cache.
                    ++handles;
                }
            }
            assert(handles == 3); // Root, /system and /config; no stale placeholder handle.
            // Destroy the real adapter cache first while its device vnode lives.
            destroy(mounts[0]); mounts[0] = nullptr;
            assert(writer_closes == 1 && !recovery_needed && device->refcount == 7);
            cleanup();
            // A successful mount after optional cache OOM must not terminate
            // the sweep before the mandatory private tree allocations.
            if (failed_allocation_size) continue;
            break;
        }
        ++failures;
        assert(result == -ENOMEM && !memcmp(rootdir, &previous, sizeof(vfs_node)));
        assert(live_allocations == baseline && device->refcount == 7 && !mounts[0]);
        assert(!recovery_needed);
        cleanup();
    }
    assert(failures >= 12);
    assert(cache_fallbacks == 1 && cached_mounts == 1);
    fixture();
    assert(mount_volume("/dev/nvme0p0", rootdir, true) == -EINVAL && !writer_opens);
    cleanup();
    fixture();
    vfs_node previous = *rootdir;
    writer_close_error = -EIO;
    fail_first_private_child = true;
    assert(mount_volume("/dev/nvme0p0", rootdir, true, &binding) == -ENOMEM);
    fail_allocation = -1;
    assert(!memcmp(rootdir, &previous, sizeof(vfs_node)) && writer_closes == 1 && recovery_needed);
    // This is the final scenario: failed cleanup intentionally retains every
    // device/DMA lifetime until a simulated machine reset (host process exit).
    assert(quarantined_mounts && quarantined_mounts->io_failed && quarantined_mounts->quarantined);
    assert(lease_held && lease_poisons && device->refcount == 8 && live_allocations);
}
int main()
{
    publication_identity_and_covered_node();
    publication_rejects_without_mutation();
    adapter_private_oom_and_close_failure();
    std::puts("actual VFS root graft/adapter private rollback: passed");
}
