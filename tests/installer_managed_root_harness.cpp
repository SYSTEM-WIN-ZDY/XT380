// SPDX-License-Identifier: Apache-2.0
// Production callbacks, publisher, VFS mutation/close, and root commit bodies.
// Host seams replace IRQs, IME policy, aliases/links, and unrelated pseudo devices.
#include <cassert>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <fs/vfs/vfs.h>
#include <fs/vfs/tmpfs.h>
#include <task/pcb.h>

static thread_local unsigned held_locks;
static thread_local int permission_error;
static std::mutex child_mutex, allocation_mutex;
static std::atomic<int> fail_after{-1};
static std::unordered_map<void *, size_t> live;
static std::atomic<unsigned> allocation_calls;
static thread_control_block boot_task{0}, stranger{2};
static thread_local tcb_t current_task = &boot_task;
tcb_t get_current_task() { return current_task; }
void permissions_set_file_error(int error) { permission_error = error; }
static void permissions_clear_file_error() { permission_error = 0; }
struct PermissionFileChange {};
static PermissionFileChange permissions_file_change_begin(vfs_node_t, const char * = nullptr) { return {}; }
static void permissions_file_changed(const PermissionFileChange &) {}
static int permissions_file_error() { return permission_error; }
static int vfs_last_error() { return permission_error ? permission_error : EIO; }
static void host_irq_save(uint64_t *flags) { *flags = 0; ++held_locks; }
static void host_irq_restore(uint64_t) { assert(held_locks); --held_locks; }
static void vfs_child_lock() { child_mutex.lock(); ++held_locks; }
static void vfs_child_unlock() { assert(held_locks); --held_locks; child_mutex.unlock(); }
static void *checked_malloc(size_t size)
{
    assert(!held_locks);
    ++allocation_calls;
    if (fail_after.fetch_sub(1) == 0) return nullptr;
    void *pointer = std::malloc(size);
    if (pointer) { std::lock_guard<std::mutex> lock(allocation_mutex); live[pointer] = size; }
    return pointer;
}
static void *checked_calloc(size_t count, size_t size)
{
    assert(!size || count <= SIZE_MAX / size);
    void *pointer = checked_malloc(count * size);
    if (pointer) memset(pointer, 0, count * size);
    return pointer;
}
static void checked_free(void *pointer)
{
    assert(!held_locks);
    if (!pointer) return;
    { std::lock_guard<std::mutex> lock(allocation_mutex); assert(live.erase(pointer) == 1); }
    std::free(pointer);
}
static char *checked_strdup(const char *text)
{
    char *copy = static_cast<char *>(checked_malloc(strlen(text) + 1));
    if (copy) strcpy(copy, text);
    return copy;
}
static list_t list_alloc(void *data)
{
    auto *cell = static_cast<list_t>(checked_malloc(sizeof(list)));
    if (cell) *cell = {data, nullptr, nullptr};
    return cell;
}
static list_t list_delete(list_t, vfs_node_t) { assert(false); return nullptr; }
static void llist_init_head(llist_header *node) { node->next = node->prev = node; }
static void llist_append(llist_header *head, llist_header *node)
{
    node->prev = head->prev; node->next = head;
    head->prev->next = node; head->prev = node;
}
static constexpr unsigned PAGE_SIZE = 4096;
static constexpr int EOK = 0, VFS_STATUS_SUCCESS = 0, VFS_STATUS_FAILED = -1;
enum { IME_FILE_READ, IME_FILE_WRITE, IME_FILE_REMOVE, IME_FILE_MOUNT, IME_FILE_LOOKUP };
static bool vfs_check_access(vfs_node_t, const char *, int) { permissions_clear_file_error(); return true; }
static bool check_child_creation(vfs_node_t, const char *) { return true; }
static bool vfs_check_child_creation(vfs_node_t, const char *) { return true; }
static bool streq(const char *left, const char *right) { return !strcmp(left, right); }
static int empty_func() { return 0; }
static bool fs_readonly[256], fs_managed_lifetime[256], fs_unlinked_lifetime[256];
static bool fs_unmount_quiescence[256], fs_reject_overmount[256];
static vfs_finalize_node_t fs_finalize_node[256];
static vfs_checked_unmount_t fs_checked_unmount[256];
static unsigned readonly_traversals[256], path_traversals, creation_traversals;
static vfs_node_t readonly_unmounting[256], retiring_subtrees[64], rootdir;
static vfs_callback empty_callbacks;
static vfs_callback_t fs_callbacks[256] = {&empty_callbacks};
static int fs_nextid = 1;
static llist_header fs_metadata_list;
static vfs_node_t vfs_open(const char *);
static errno_t vfs_close(vfs_node_t);
static errno_t vfs_mkdir(const char *);
static int finalize_deleted_node(vfs_node_t);
static constexpr unsigned VFS_MAX_LINK_DEPTH = 40;
static constexpr size_t VFS_LINK_PATH_MAX = 4096;
static char *vfs_alias_target_dup(const char *) { return nullptr; }
static char *vfs_get_fullpath(vfs_node_t) { assert(false); return nullptr; }
static char *normalize_path(const char *) { assert(false); return nullptr; }
static size_t vfs_readlink_internal(vfs_node_t, char *, size_t) { assert(false); return size_t(-1); }
static void write_serial_fmt(const char *, ...) { assert(false); }
static vfs_node_t vfs_child_find(vfs_node_t parent, const char *name)
{
    vfs_child_lock();
    vfs_node_t found = nullptr;
    for (list_t cell = parent->child; cell; cell = cell->next)
    {
        auto *node = static_cast<vfs_node_t>(cell->data);
        if (!(node->type & file_delete) && !strcmp(node->name, name)) { found = node; break; }
    }
    vfs_child_unlock();
    return found;
}
struct epoll_file_t { void *watches; };
struct epoll_watch_t {};
static void *queue_dequeue(void *) { assert(false); return nullptr; }
static void queue_destroy(void *) { assert(false); }
#define unlikely(value) (value)
#define callbackof(node, method) (fs_callbacks[(node)->fsid]->method)
#define malloc checked_malloc
#define calloc checked_calloc
#define free checked_free
#define strdup checked_strdup
#include "managed_vfs.inc"
#include "managed_tmpfs.inc"
#undef malloc
#undef calloc
#undef free
#undef strdup

namespace xjpak2 { struct Plan { bool validated, legacy_v1; }; }
static uint64_t source_epoch = 1;
static int source_error;
namespace installer
{
int session_root_package_view(xjpak2::Plan *plan, uint64_t *epoch)
{
    assert(!held_locks);
    *plan = {true, true}; *epoch = source_epoch;
    return source_error;
}
}
#include "managed_mode.inc"

static void detach_cache(vfs_node_t node)
{
    auto *parent = node->parent;
    list_t cell = parent->child;
    while (cell && cell->data != node) cell = cell->next;
    assert(cell);
    if (cell->prev) cell->prev->next = cell->next;
    else parent->child = cell->next;
    if (cell->next) cell->next->prev = cell->prev;
    checked_free(cell); checked_free(node->name); checked_free(node);
}
static void stage(TmpfsPrivateTree *tree)
{
    assert(!tmpfs_private_begin(tree, {32768, 64ULL << 20}));
    assert(!tmpfs_private_add(tree, "/", true, nullptr, 0, 0755, 0, 0));
    for (const char *path : {"/dev", "/apps", "/apps/installer", "/config", "/tmp", "/payload",
                             "/payload/deep", "/payload/deep/nested"})
        assert(!tmpfs_private_add(tree, path, true, nullptr, 0, 0755, 0, 0));
    assert(!tmpfs_private_add(tree, "/apps/installer/installer.elf", false, "ELF", 3, 0755, 0, 0));
    assert(!tmpfs_private_add(tree, "/config/README.md", false, "guide", 5, 0644, 0, 0));
    auto *state = static_cast<PrivateTree *>(tree->state);
    for (unsigned i = 0; state->entry_count < 95; ++i)
    {
        char path[80]; snprintf(path, sizeof(path), "/payload/deep/nested/item-%u", i);
        assert(!tmpfs_private_add(tree, path, false, "payload", 7, 0644, 0, 0));
    }
    assert(state->entry_count == 95 && !tmpfs_private_seal(tree));
}
static int pseudo_marker;
static errno_t pseudo_mount(const char *source, vfs_node_t node)
{
    assert(!held_locks);
    if (source != reinterpret_cast<const char *>(123)) return -EINVAL;
    assert(!node->handle && node->fsid == 0 && node->refcount == 2);
    node->handle = &pseudo_marker;
    return 0;
}

int main(int argc, char **)
{
    assert(managed_memory_limit == (256ULL << 20));
    assert(ram_budget(160, 74485624));
    assert(ram_budget(2, (256ULL << 20) - 4096 - 2 * 1024));
    assert(!ram_budget(2, (256ULL << 20) - 4096 - 2 * 1024 + 1));
    assert(!ram_budget(32769, 0));
    llist_init_head(&fs_metadata_list);
    empty_callbacks.open = [](void *, const char *, vfs_node_t) {};
    empty_callbacks.stat = [](void *, vfs_node_t) -> errno_t { return 0; };
    empty_callbacks.close = [](void *) {};
    rootdir = vfs_node_alloc(nullptr, "/"); rootdir->type = file_dir; rootdir->refcount = 7;
    vfs_node_t stable_root = rootdir, kernel_cwd = rootdir;
    vfs_callback dev_callbacks = ram_callbacks;
    dev_callbacks.open = empty_callbacks.open;
    dev_callbacks.stat = empty_callbacks.stat;
    dev_callbacks.close = empty_callbacks.close;
    int dev_id = 0;
    assert(!vfs_regist_checked("devtest", &dev_callbacks, 0, 0, &dev_id));
    vfs_node_t dev = vfs_node_alloc(rootdir, "dev");
    dev->type = file_dir; dev->is_mount = true; dev->fsid = dev_id; dev->root = dev; dev->handle = &pseudo_marker;
    vfs_node_t source = vfs_node_alloc(dev, "source"); source->type = file_block; source->refcount = 6;
    void *source_handle = source->handle;
    stage(&installer::private_root);
    installer::root_owner = &boot_task; installer::root_owner_tid = 0;
    installer::root_snapshot = {1, 95, 0, 0, installer::RootStageState::sealed, false};
    auto *state = static_cast<PrivateTree *>(installer::private_root.state);
    vfs_node_t private_root_node = state->root;
    assert(!installer_root_is_tmpfs_ready());
    source_epoch = 2;
    assert(installer::root_publish_private() == -ESTALE && !installer_root_is_tmpfs_ready());
    source_epoch = 1; source_error = -EIO;
    assert(installer::root_publish_private() == -EIO && !installer_root_is_tmpfs_ready());
    source_error = 0;
    fail_after = 0;
    assert(installer::root_publish_private() == -ENOMEM && !managed_root_id && fs_nextid == 2);
    fail_after = -1;
    vfs_node_t obstruction = vfs_node_alloc(rootdir, "unexpected"); obstruction->type = file_dir;
    assert(installer::root_publish_private() == -EBUSY && !installer_root_is_tmpfs_ready());
    assert(state->root == private_root_node && private_root_node->fsid == 0 && rootdir->handle == nullptr);
    for (PrivateEntry *entry = state->entries; entry; entry = entry->next)
        assert(entry->node->refcount == 1 && !entry->backend_pin && !entry->node->fsid);
    detach_cache(obstruction);
    current_task = &stranger;
    assert(installer::root_publish_private() == -EPERM);
    current_task = &boot_task;
    assert(!installer::root_publish_private() && installer_root_is_tmpfs_ready());
    assert(rootdir == stable_root && kernel_cwd == stable_root && rootdir->refcount == 7);
    assert(state->root == rootdir && static_cast<PrivateEntry *>(rootdir->handle)->node == rootdir);
    assert(dev->parent == rootdir && dev->root == dev && dev->handle == &pseudo_marker);
    assert(source->parent == dev && source->handle == source_handle && source->refcount == 6);
    assert(state->entry_count == 94 && state->published);
    assert(tmpfs_private_discard(&installer::private_root) == -EBUSY);
    assert(ram_unmount_checked(rootdir->handle) == -EBUSY);
    vfs_node_t resource = vfs_open("/payload/deep/nested/item-0");
    char buffer[512] = {};
    assert(resource && vfs_read(resource, buffer, 0, sizeof(buffer)) == 7 && !memcmp(buffer, "payload", 7));
    vfs_close(resource);

    // Every allocation point in ordinary create must roll back its hidden node.
    uint64_t entries = state->entry_count;
    for (int fail = 0; fail < 6; ++fail)
    {
        fail_after = fail;
        assert(vfs_mkfile("/tmp/failure") < 0);
        fail_after = -1;
        assert(!vfs_open("/tmp/failure") && state->entry_count == entries);
    }
    assert(!vfs_mkdir("/tmp/config") && !vfs_mkfile("/tmp/config/value"));
    vfs_node_t file = vfs_open("/tmp/config/value");
    char word[] = "setting";
    assert(file && vfs_write(file, word, 4, 7) == 7 && file->size == 11);
    memset(buffer, 0xff, sizeof(buffer));
    assert(vfs_read(file, buffer, 0, sizeof(buffer)) == 11 && !memcmp(buffer, "\0\0\0\0setting", 11));
    fail_after = 0;
    assert(vfs_write(file, word, 0, 7) == size_t(-1) && permissions_file_error() == ENOMEM);
    fail_after = -1;
    assert(file->size == 11 && !vfs_resize_fast(file, 3) && file->size == 3);
    assert(!vfs_resize_fast(file, 16));
    memset(buffer, 0xff, sizeof(buffer));
    assert(vfs_read(file, buffer, 0, sizeof(buffer)) == 16);
    for (unsigned i = 0; i < 16; ++i) assert(!buffer[i]);
    assert(!ram_rename(file->handle, "/tmp/renamed"));
    assert(!vfs_open("/tmp/config/value"));
    assert(!vfs_mkfile("/tmp/existing"));
    assert(ram_rename(file->handle, "/tmp/existing") == -EEXIST);
    assert(ram_callbacks.link(rootdir->handle, "x", file) == -EOPNOTSUPP);
    assert(ram_callbacks.ioctl(file->handle, IOBLKSYNC, nullptr) == 0);

    // Readers retain their own descriptor across resize and unlink. Repeated
    // shrinking/growing retires thousands of buffers under ASan pressure.
    vfs_node_t reader = vfs_open("/tmp/renamed");
    std::atomic<bool> begin{false};
    std::thread reading([&] {
        while (!begin.load()) std::this_thread::yield();
        for (unsigned i = 0; i < 5000; ++i)
        {
            char bytes[256];
            size_t count = ram_read(reader->handle, bytes, 0, sizeof(bytes));
            assert(count <= sizeof(bytes));
        }
        vfs_close(reader);
    });
    std::thread resizing([&] {
        begin = true;
        for (unsigned i = 0; i < 2000; ++i)
        {
            assert(!ram_change(static_cast<PrivateEntry *>(file->handle), i % 257, nullptr, 0, 0));
            assert(ram_write(file->handle, word, i % 32, 7) == 7);
        }
    });
    vfs_node_t unlink_reference = vfs_open("/tmp/renamed");
    assert(!vfs_delete_owned(unlink_reference) && !vfs_open("/tmp/renamed"));
    resizing.join(); reading.join();
    assert(file->type & file_unlinked);
    assert(!vfs_close(file)); // Last reference finalizes entry and data once.

    // Normal mkdir gets a permanent backend pin. An arbitrary overmount is
    // rejected; only the boot handoff can release an unused empty directory.
    assert(!vfs_mkdir("/proc"));
    vfs_node_t proc = vfs_open("/proc");
    assert(proc && proc->refcount == 3 && vfs_mount(reinterpret_cast<const char *>(123), proc) < 0);
    assert(permissions_file_error() == EBUSY && vfs_close_cached_backend(proc) == -EBUSY);
    assert(installer::root_prepare_mountpoint("/proc") == -EBUSY); // Extra open.
    vfs_close(proc);
    current_task = &stranger;
    assert(installer::root_prepare_mountpoint("/proc") == -EPERM);
    current_task = &boot_task;
    assert(installer::root_prepare_mountpoint("/tmp") == -EBUSY); // Nonempty.
    assert(installer::root_prepare_mountpoint("/dev") == -EBUSY);
    assert(!installer::root_prepare_mountpoint("/proc"));
    proc = vfs_open("/proc");
    assert(proc && proc->fsid == 0 && !proc->handle && proc->refcount == 2);
    vfs_callback pseudo = ram_callbacks; pseudo.mount = pseudo_mount;
    int pseudo_id = 0;
    assert(!vfs_regist_checked("pseudo", &pseudo, 0, 0, &pseudo_id));
    assert(!vfs_mount(reinterpret_cast<const char *>(123), proc) && proc->is_mount && proc->fsid == pseudo_id);
    vfs_close(proc);
    // The production resolver leaves errno zero on a missing cached name.
    // The former ENOENT-only branch returned -EIO before ever calling mkdir.
    assert(!vfs_open("/pipe") && permissions_file_error() == 0 && vfs_last_error() == EIO);
    int pipe_result = installer::root_prepare_mountpoint("/pipe");
    if (argc > 1)
    {
        assert(pipe_result == -EIO && !vfs_open("/pipe"));
        puts("original ENOENT-only handoff reproduces production -EIO before mkdir");
        return 0;
    }
    assert(!pipe_result); // Real mkdir + lookup + handoff.
    assert(rootdir == stable_root && dev->parent == rootdir && source->refcount == 6);
    assert(!held_locks && allocation_calls > 4000);
    puts("actual managed-root publication and runtime passed: 94 records, identity/rollback/OOM, create/write/resize/rename/unlink, 5000 concurrent reads, mount handoff");
}
