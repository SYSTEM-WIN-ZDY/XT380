#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

using errno_t = int;
constexpr int EOK = 0, VFS_STATUS_FAILED = -1, VFS_STATUS_SUCCESS = 0;
constexpr unsigned PAGE_SIZE = 4096;
struct list { void *data; list *prev; list *next; };
using list_t = list *;
struct llist_header { void *next; void *previous; };
#include "vfs_readonly_api.inc"
#include "vfs_fd_api.inc"

enum { IME_FILE_READ, IME_FILE_WRITE, IME_FILE_REMOVE, IME_FILE_MOUNT,
       IME_FILE_LOOKUP, IME_FILE_LIST, IME_FILE_STAT, IME_FILE_READ_WRITE };
using ImeFileOperation = int;
static thread_local int error, held_locks;
struct process;
using pcb_t = process *;
enum TaskStatus { RUNNING, DEATH, OUT, ZOMBIE, WAIT };
struct task
{
    pcb_t parent_group = nullptr;
    TaskStatus status = RUNNING;
    std::atomic<bool> referenced{false};
    uint64_t tid = 1;
};
using tcb_t = task *;
static thread_local tcb_t current;
static tcb_t get_current_task() { return current; }
static std::atomic<bool> policy_allows{true};
static std::atomic<bool> deny_remove{false};
static bool ime_vfs_access(vfs_node_t, const char *, ImeFileOperation operation)
{
    return policy_allows && !(deny_remove && operation == IME_FILE_REMOVE);
}
static void permissions_clear_file_error() { error = 0; }
static int permissions_file_error() { return error; }
static void permissions_set_file_error(int value) { error = value; }
static bool permissions_file_link(vfs_node_t, const char *) { return true; }
static bool permissions_file_move(vfs_node_t, const char *) { return true; }
struct PermissionFileChange {};
static PermissionFileChange permissions_file_change_begin(vfs_node_t, const char * = nullptr) { return {}; }
static void permissions_file_changed(const PermissionFileChange &) {}
struct spin_t { std::mutex mutex; };
#define SPIN_INIT {}
static spin_t vfs_child_list_lock;
static thread_local bool observe_dup_lock;
static std::atomic<bool> dup_reached_lock;
static void spin_lock(spin_t *lock)
{
    assert(!held_locks);
    if (observe_dup_lock && lock == &vfs_child_list_lock) dup_reached_lock = true;
    lock->mutex.lock();
    ++held_locks;
}
static void spin_unlock(spin_t *lock) { assert(held_locks == 1); --held_locks; lock->mutex.unlock(); }
constexpr int MUTEX_UNLOCKED = 0;
struct mutex_t
{
    spin_t lock;
    int state;
    tcb_t owner;
    void *wait_queue;
    size_t rcc;
    bool rec;
    std::recursive_mutex value{};
};
static std::atomic<unsigned> creation_mutex_waits{0};
static int mutex_lock(mutex_t *mutex)
{
    assert(!held_locks);
    if (!mutex->value.try_lock())
    {
        ++creation_mutex_waits;
        mutex->value.lock();
    }
    return 0;
}
static int mutex_unlock(mutex_t *mutex) { assert(!held_locks); mutex->value.unlock(); return 0; }
struct pipe_info_t { spin_t lock; int write_fds, read_fds; };
struct pipe_specific_t { bool write; pipe_info_t *info; };
static void write_serial_fmt(const char *, ...) {}
#define streq(a, b) (!strcmp(a, b))
#define unlikely(value) (value)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define callbackof(node, name) (fs_callbacks[(node)->fsid]->name)
#define list_first(head, variable, condition) ({ \
    void *found = nullptr; \
    for (list_t entry = (head); entry; entry = entry->next) { \
        void *variable = entry->data; \
        if (condition) { found = variable; break; } \
    } \
    found; \
})

static std::atomic<int> fail_allocation{-1};
static std::atomic<int> live_allocations{0};
static void *checked_malloc(size_t size)
{
    assert(!held_locks);
    int count = fail_allocation.load();
    if (count >= 0 && fail_allocation.fetch_sub(1) == 0) return nullptr;
    void *result = std::malloc(size);
    if (result) ++live_allocations;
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
    char *copy = static_cast<char *>(checked_malloc(strlen(text) + 1));
    if (copy) memcpy(copy, text, strlen(text) + 1);
    return copy;
}
static list_t list_alloc(void *data)
{
    auto *node = static_cast<list_t>(checked_malloc(sizeof(list)));
    if (node) *node = {data, nullptr, nullptr};
    return node;
}
static list_t list_prepend(list_t head, void *data)
{
    list_t node = list_alloc(data);
    if (!node) return head;
    node->next = head;
    if (head) head->prev = node;
    return node;
}
static list_t list_delete(list_t head, void *data)
{
    for (list_t node = head; node; node = node->next)
    {
        if (node->data != data) continue;
        if (node->prev) node->prev->next = node->next;
        else head = node->next;
        if (node->next) node->next->prev = node->prev;
        // Existing generic list deletion frees under its caller's lock. The
        // RO tests require rejection before that mutation path is entered.
        checked_free(node);
        break;
    }
    return head;
}
static list_t list_free_with(list_t head, void (*destroy)(void *))
{
    while (head)
    {
        list_t next = head->next;
        destroy(head->data);
        checked_free(head);
        head = next;
    }
    return nullptr;
}
struct epoll_watch_t { void *target; };
static void fd_watch_release(void *) { std::abort(); }
struct epoll_file_t { void *watches; };
static void *queue_dequeue(void *) { return nullptr; }
static void queue_destroy(void *) {}
extern vfs_node_t rootdir;
static vfs_callback_t fs_callbacks[256];
static int fs_nextid = 2;
vfs_node_t vfs_node_alloc(vfs_node_t, const char *);
errno_t vfs_close(vfs_node_t);
void vfs_child_lock();
void vfs_child_unlock();
#ifdef VFS_TEST_REAL_FD_STATE
int fd_share_description(fd_file_handle *, fd_file_handle *);
int fd_retire_handle(fd_file_handle *);
#else
// Open-file state itself is covered by the FD production harness. This
// fixture keeps the real VFS duplicate/reference-count boundary unchanged.
static int fd_share_description(fd_file_handle *source, fd_file_handle *copy)
{
    assert(!held_locks);
    copy->offset = source->offset;
    copy->flags = source->flags;
    return 0;
}
static int fd_retire_handle(fd_file_handle *handle)
{
    int error = vfs_close(handle->node);
    checked_free(handle);
    return error;
}
#endif
vfs_node_t vfs_open(const char *);
vfs_node_t vfs_open_no_follow(const char *);
char *normalize_path(const char *);
void vfs_free(vfs_node_t);
static std::string metadata_alias_path, metadata_alias_target;
static char *vfs_alias_target_dup(const char *path)
{
    return metadata_alias_path == path ? checked_strdup(metadata_alias_target.c_str()) : nullptr;
}
char *vfs_get_fullpath(vfs_node_t node);
static char *kernel_strrchr(const char *text, int byte) { return const_cast<char *>(std::strrchr(text, byte)); }
constexpr size_t USER_PATH_MAX = 4096;
static int copy_string_from_user(char **output, const char *input, size_t)
{
    *output = checked_strdup(input);
    return *output ? 0 : -ENOMEM;
}
static char *vfs_cwd_path_build(const char *input) { return checked_strdup(input); }
static int resolve_user_path_at(int, const char *input, char **output)
{
    return copy_string_from_user(output, input, USER_PATH_MAX);
}
#define SYSCALL_FAULT_(value) uint64_t(-int64_t(value))
#define sys_(name) static uint64_t sys_##name([[maybe_unused]] uint64_t arg0, [[maybe_unused]] uint64_t arg1, \
                                              [[maybe_unused]] uint64_t arg2 = 0)
#define EXPORT_SYMBOL(name)
#define malloc checked_malloc
#define free checked_free
#define strdup checked_strdup
#define strrchr kernel_strrchr
// This isolated VFS fixture has no event subscribers. The production inotify
// queue/retirement backend is exercised separately by inotify_harness.cpp.
constexpr uint32_t IN_CREATE = 0x100, IN_MODIFY = 2;
static void inotify_flush_readiness() {}
static void inotify_vfs_child_locked(vfs_node_t, vfs_node_t, const char *, uint32_t) { assert(held_locks); }
static void inotify_vfs_unlink_locked(vfs_node_t, vfs_node_t, const char *) { assert(held_locks); }
static void inotify_vfs_move_locked(vfs_node_t, vfs_node_t, const char *) { assert(held_locks); }
static void inotify_vfs_event(vfs_node_t, uint32_t) { assert(!held_locks); }
static int ext4_fixture_fsid = -1;
static int ext4_mapping_unmount_error;
static bool ext4fs_owns_node(vfs_node_t root) { return root && root->fsid == ext4_fixture_fsid; }
static int ext4fs_prepare_mapping_unmount(vfs_node_t root)
{
    assert(!held_locks && ext4fs_owns_node(root));
    return ext4_mapping_unmount_error;
}
#include "vfs_readonly_production.inc"
#include "vfs_unlink_production.inc"
#undef malloc
#undef free
#undef strdup
#undef strrchr

static std::atomic<unsigned> mutations{0};
static unsigned unmounts;
static std::mutex barrier_mutex;
static std::condition_variable barrier;
static bool block_lookup, block_teardown, entered, released;
static bool block_creation, block_prepare, stat_clears_error;
static const char *block_creation_name;
static int creation_error = EROFS, erase_error = EROFS, rename_error = EROFS, resize_error, write_error, prepare_error;
static unsigned preparations;
static uint16_t expected_mode;
static uint32_t expected_owner, expected_group;
static thread_local bool worker_lookup;
static vfs_node_t mount_node;
static vfs_node_t stat_barrier_node;

static void pause_at_barrier()
{
    assert(!held_locks);
    std::unique_lock<std::mutex> lock(barrier_mutex);
    entered = true;
    barrier.notify_all();
    barrier.wait(lock, [] { return released; });
}
static errno_t stat_node(void *, vfs_node_t node)
{
    if (worker_lookup && block_lookup && node == (stat_barrier_node ? stat_barrier_node : mount_node))
        pause_at_barrier();
    if (stat_clears_error) permissions_clear_file_error();
    return 0;
}
static void open_node(void *, const char *, vfs_node_t node) { node->handle = node; }
static void close_node(void *) { assert(!held_locks); }
static errno_t mutate(void *, const char *, vfs_node_t node)
{
    ++mutations;
    if (block_creation && (!block_creation_name || !strcmp(node->name, block_creation_name))) pause_at_barrier();
    if (creation_error) { permissions_set_file_error(creation_error); return -creation_error; }
    assert(node->mode == expected_mode && node->owner == expected_owner && node->group == expected_group);
    node->handle = node;
    return 0;
}
static errno_t erase(void *parent, vfs_node_t)
{
    ++mutations;
    assert(static_cast<vfs_node_t>(parent)->refcount >= 2);
    if (erase_error) permissions_set_file_error(erase_error);
    return -erase_error;
}
static errno_t rename_node(void *, const char *)
{
    ++mutations;
    if (rename_error) permissions_set_file_error(rename_error);
    return -rename_error;
}
static void resize_node(void *, uint64_t) { ++mutations; if (resize_error) permissions_set_file_error(resize_error); }
static size_t read_node(void *, void *buffer, size_t offset, size_t size)
{
    const char data[] = "data";
    size_t count = offset < 4 ? MIN(size, 4 - offset) : 0;
    memcpy(buffer, data + MIN(offset, size_t(4)), count);
    return count;
}
static size_t write_node(void *, const void *, size_t, size_t size)
{
    ++mutations;
    if (write_error) { permissions_set_file_error(write_error); return size_t(-1); }
    return size;
}
static int prepare_unmount(void *)
{
    assert(!held_locks);
    ++preparations;
    if (block_prepare) pause_at_barrier();
    return prepare_error ? -prepare_error : 0;
}
static void teardown(void *)
{
    ++unmounts;
    if (block_teardown) pause_at_barrier();
}
static vfs_node_t child(vfs_node_t parent, const char *name, int type = file_none)
{
    vfs_node_t node = vfs_node_alloc(parent, name);
    assert(node);
    node->type = type;
    node->handle = node;
    node->size = type == file_none ? 4 : 0;
    return node;
}
static void fixture(bool managed = false)
{
    static vfs_callback callbacks = {};
    callbacks.open = open_node;
    callbacks.close = close_node;
    callbacks.stat = stat_node;
    callbacks.read = read_node;
    callbacks.write = write_node;
    callbacks.mkdir = callbacks.mkfile = callbacks.link = callbacks.symlink = mutate;
    callbacks.del = erase;
    callbacks.rename = rename_node;
    callbacks.resize = resize_node;
    callbacks.unmount = teardown;
    fs_callbacks[0] = fs_callbacks[1] = &callbacks;
    rootdir = child(nullptr, "/", file_dir);
    mount_node = child(rootdir, "ro", file_dir);
    mount_node->fsid = 1;
    mount_node->root = mount_node;
    mount_node->is_mount = true;
    child(mount_node, "file");
    vfs_node_t directory = child(mount_node, "dir", file_dir);
    child(directory, "leaf");
    child(mount_node, "link", file_symlink)->linkname = checked_strdup("dir/leaf");
    child(mount_node, "dirlink", file_symlink)->linkname = checked_strdup("dir");
    vfs_set_readonly(1, !managed);
    vfs_set_managed_lifetime(1, managed);
    vfs_set_prepare_unmount(1, nullptr);
    vfs_set_link_node(1, nullptr);
    vfs_set_finalize_node(1, nullptr);
    vfs_set_name_lookup(1, nullptr);
    vfs_set_unlinked_lifetime(1, false);
    block_creation = block_prepare = stat_clears_error = false;
    block_creation_name = nullptr;
    resize_error = write_error = prepare_error = 0;
    erase_error = rename_error = EROFS;
    creation_error = managed ? EIO : EROFS;
    expected_mode = 0;
    expected_owner = expected_group = 0;
    deny_remove = false;
}
static void cleanup()
{
    vfs_node_t old = rootdir;
    rootdir = nullptr;
    assert(release_cached_links(old) == 0);
    vfs_free(old);
}

static unsigned endpoint_opens, endpoint_closes;

// Socket directory entries must not allocate regular-file backing storage.
constexpr unsigned TMPFS_REGISTER_ID = 2;
static void mm_op_lock_acquire() { assert(!held_locks); }
static void mm_op_lock_release() { assert(!held_locks); }
static void *memfile_create_backing(vfs_node_t) { std::abort(); }
static vfs_callback *memfile_backing_callbacks() { std::abort(); }
static void *checked_calloc(size_t count, size_t size)
{
    auto *data = checked_malloc(count * size);
    if (data) memset(data, 0, count * size);
    return data;
}
#define calloc checked_calloc
#define free checked_free
#define strdup checked_strdup
#include "tmpfs_socket.inc"
#undef calloc
#undef free
#undef strdup

static void tmpfs_socket_unlink_and_rebind()
{
    fixture();
    tmpfs_id = 2;
    vfs_callback callbacks = {};
    callbacks.open = tmpfs_open;
    callbacks.close = tmpfs_close;
    callbacks.stat = tmpfs_stat;
    callbacks.mkfile = tmpfs_mkfile;
    callbacks.del = tmpfs_delete;
    fs_callbacks[tmpfs_id] = &callbacks;
    vfs_set_unlinked_lifetime(tmpfs_id, true);
    vfs_node_t parent = child(rootdir, "tmp", file_dir);
    parent->root = parent;
    assert(!tmpfs_mount(reinterpret_cast<const char *>(TMPFS_REGISTER_ID), parent));
    uint64_t first = 0, second = 0;
    assert(!vfs_create_tmpfs_socket(parent, "socket", 0700, 101, 102, first));
    assert(vfs_create_tmpfs_socket(parent, "socket", 0700, 101, 102, second) == -EEXIST);
    auto held = vfs_open_scoped(rootdir, parent, "socket", true);
    assert(held && held->type == file_socket && held->mode == 0140700 && !tmpfs_is_memory_file(held));
    assert(held->owner == 101 && held->group == 102 && held->inode == first && first);
    assert(!vfs_delete_owned(vfs_open_no_follow("/tmp/socket")) && parent->refcount == 2);
    assert(!vfs_open("/tmp/socket") && (held->type & file_unlinked));
    assert(!vfs_create_tmpfs_socket(parent, "socket", 0755, 103, 104, second) && first != second);
    assert(!vfs_close(held) && parent->refcount == 1);
    auto replacement = vfs_open("/tmp/socket");
    assert(replacement && replacement->inode == second && replacement->mode == 0140755);
    assert(!vfs_delete_owned(replacement) && parent->refcount == 1);
    assert(!vfs_delete_owned(vfs_open("/tmp")) && !tmpfs_entries);
    fs_callbacks[tmpfs_id] = nullptr;
    tmpfs_id = 0;
    cleanup();
}
static void endpoint_open(void *, const char *, vfs_node_t node)
{
    assert(!held_locks);
    ++endpoint_opens;
    node->handle = node;
}
static void endpoint_close(void *)
{
    assert(!held_locks);
    ++endpoint_closes;
}

static void metadata_lookup_refuses_endpoints_without_open_or_close()
{
    fixture();
    vfs_callback callbacks = *fs_callbacks[1];
    callbacks.open = endpoint_open;
    callbacks.close = endpoint_close;
    fs_callbacks[2] = &callbacks;
    endpoint_opens = endpoint_closes = 0;
    for (unsigned kind : {file_pipe, file_ptmx, file_pts})
    {
        vfs_node_t endpoint = child(rootdir, "endpoint", kind);
        endpoint->fsid = 2;
        // Both a fresh endpoint and an already active endpoint must be refused
        // before the resolver pins it or dispatches open/stat/close callbacks.
        for (bool active : {false, true})
        {
            endpoint->handle = active ? endpoint : nullptr;
            unsigned opens = endpoint_opens, closes = endpoint_closes;
            assert(!vfs_open_metadata("/endpoint", true) && vfs_last_error() == EOPNOTSUPP);
            assert(!vfs_open_metadata("/endpoint/trailing", true) && vfs_last_error() == EOPNOTSUPP);
            assert(endpoint->refcount == 1 && endpoint_opens == opens && endpoint_closes == closes);
        }

        vfs_node_t link = child(rootdir, "endpoint-link", file_symlink);
        link->linkname = checked_strdup("/endpoint");
        assert(!vfs_open_metadata("/endpoint-link", true) && vfs_last_error() == EOPNOTSUPP);
        assert(!link->linkto && link->refcount == 1 && endpoint->refcount == 1);
        // A legacy cache owns this extra reference. Rejection must never drop
        // that reference or call the endpoint's descriptor close callback.
        link->linkto = endpoint;
        ++endpoint->refcount;
        unsigned opens = endpoint_opens, closes = endpoint_closes;
        assert(!vfs_open_metadata("/endpoint-link", true) && vfs_last_error() == EOPNOTSUPP);
        assert(endpoint->refcount == 2 && link->linkto == endpoint && link->refcount == 1);
        vfs_node_t symbolic = vfs_open_metadata("/endpoint-link", false);
        assert(symbolic == link && link->refcount == 2);
        vfs_close(symbolic);
        assert(endpoint_opens == opens && endpoint_closes == closes);
        link->linkto = nullptr;
        --endpoint->refcount;

        metadata_alias_path = "/endpoint-alias";
        metadata_alias_target = "/endpoint";
        assert(!vfs_open_metadata("/endpoint-alias", true) && vfs_last_error() == EOPNOTSUPP);
        assert(endpoint->refcount == 1 && endpoint_opens == opens && endpoint_closes == closes);
        metadata_alias_path.clear();
        metadata_alias_target.clear();

        endpoint->handle = nullptr;
        vfs_node_t ordinary = vfs_open("/endpoint");
        assert(ordinary == endpoint && endpoint_opens == opens + 1);
        vfs_close(ordinary);
        assert(endpoint_closes == closes + 1 && endpoint->refcount == 1);

        // Isolate fixture cleanup from descriptor semantics being asserted.
        endpoint->type = file_none;
        endpoint->fsid = 1;
        checked_free(endpoint->name);
        endpoint->name = checked_strdup("finished-endpoint");
        checked_free(link->name);
        link->name = checked_strdup("finished-link");
    }
    vfs_node_t ordinary = vfs_open_metadata("/ro/file", true);
    assert(ordinary && ordinary->refcount == 2);
    vfs_close(ordinary);
    cleanup();
    fs_callbacks[2] = nullptr;
}
static unsigned children(vfs_node_t parent)
{
    unsigned count = 0;
    for (list_t node = parent->child; node; node = node->next) ++count;
    return count;
}
static void expect_readonly(int result)
{
    assert(result < 0);
    assert(vfs_last_error() == EROFS);
}
static void mutation_and_links()
{
    fixture();
    unsigned before = children(mount_node);
    expect_readonly(vfs_mkdir("/ro/missing/child"));
    expect_readonly(vfs_mkfile("/ro/missing"));
    expect_readonly(vfs_link("/ro/new-hardlink", "/ro/file"));
    expect_readonly(vfs_symlink("/ro/new-symlink", "/ro/file"));
    assert(children(mount_node) == before && mount_node->refcount == 1);
    vfs_node_t file = vfs_open("/ro/file");
    assert(file && file->refcount == 2);
    char data[4];
    assert(vfs_read(file, data, 0, sizeof(data)) == 4 && !memcmp(data, "data", 4));
    expect_readonly(int(vfs_write(file, data, 0, sizeof(data))));
    expect_readonly(vfs_resize(file, 1));
    expect_readonly(vfs_resize_fast(file, 1));
    expect_readonly(vfs_rename(file, "/renamed"));
    expect_readonly(vfs_delete(file));
    assert(file->size == 4 && !(file->type & file_delete));
    vfs_close(file);
    vfs_node_t link = vfs_open_no_follow("/ro/link");
    expect_readonly(vfs_delete(link));
    expect_readonly(vfs_rename(link, "/renamed-link"));
    vfs_close(link);
    vfs_node_t mutable_link = child(rootdir, "mutable-link", file_symlink);
    mutable_link->linkname = checked_strdup("/ro/file");
    expect_readonly(vfs_rename(mutable_link, "/ro/renamed-link"));
    assert(mutable_link->parent == rootdir && !strcmp(mutable_link->name, "mutable-link"));
    assert(!mutations);
    for (unsigned i = 0; i < 1000; ++i)
    {
        for (const char *path : {"/ro/link", "/ro/dirlink/leaf", "/ro/dirlink/.."})
        {
            vfs_node_t opened = vfs_open(path);
            assert(opened);
            vfs_close(opened);
        }
        assert(!vfs_open("/ro/dirlink/missing"));
    }
    link = vfs_child_find(mount_node, "link");
    assert(!link->linkto && !(link->type & file_proxy));
    assert(mount_node->refcount == 1);
    assert(vfs_unmount("/ro") == 0);
    assert(!mount_node->is_mount && !mount_node->child);
    cleanup();
}
static void busy_references_and_allocation_failure()
{
    fixture();
    vfs_node_t file = vfs_open("/ro/dir/leaf");
    assert(vfs_unmount("/ro") == -1 && vfs_last_error() == EBUSY);
    assert(mount_node->is_mount && file->size == 4);
    vfs_close(file);
    vfs_node_t root_handle = vfs_open("/ro");
    assert(vfs_unmount("/ro") == -1 && vfs_last_error() == EBUSY);
    vfs_close(root_handle);
    unsigned count = children(rootdir);
    for (int allocation = 0; allocation < 3; ++allocation)
    {
        fail_allocation = allocation;
        assert(!vfs_node_alloc(rootdir, "allocation-failure"));
        fail_allocation = -1;
        assert(children(rootdir) == count);
    }
    assert(vfs_unmount("/ro") == 0);
    cleanup();
}
static void begin_barrier(bool lookup)
{
    entered = released = false;
    block_lookup = lookup;
    block_teardown = !lookup;
}
static void await_barrier()
{
    std::unique_lock<std::mutex> lock(barrier_mutex);
    barrier.wait(lock, [] { return entered; });
}
static void release_barrier()
{
    std::lock_guard<std::mutex> lock(barrier_mutex);
    released = true;
    barrier.notify_all();
}
static void concurrent_lookup_and_creation(bool managed = false)
{
    for (bool creation : {false, true})
    {
        fixture(managed);
        begin_barrier(true);
        std::thread worker([creation, managed] {
            worker_lookup = true;
            if (creation)
            {
                int result = vfs_mkdir("/ro/dir/not-created");
                if (managed) assert(result < 0 && vfs_last_error() == EIO);
                else expect_readonly(result);
            }
            else
            {
                vfs_node_t file = vfs_open("/ro/dirlink/leaf");
                assert(file);
                vfs_close(file);
            }
        });
        await_barrier();
        assert(vfs_unmount("/ro") == -1 && vfs_last_error() == EBUSY);
        release_barrier();
        worker.join();
        block_lookup = false;
        assert(vfs_unmount("/ro") == 0);
        cleanup();
    }
}
static void pending_unmount_blocks_new_entries(bool managed = false)
{
    fixture(managed);
    begin_barrier(false);
    std::thread worker([] { assert(vfs_unmount("/ro") == 0); });
    await_barrier();
    assert(!vfs_open("/ro") && !vfs_open("/ro/dir/leaf"));
    assert(vfs_mkdir("/ro/ghost") == -1 && vfs_last_error() == EBUSY);
    assert(vfs_mkfile("/ro/ghost") == -1 && vfs_last_error() == EBUSY);
    assert(vfs_link("/ro/ghost", "/outside") == -1 && vfs_last_error() == EBUSY);
    assert(vfs_symlink("/ro/ghost", "/outside") == -1 && vfs_last_error() == EBUSY);
    assert(children(rootdir) == 1);
    release_barrier();
    worker.join();
    block_teardown = false;
    assert(!mount_node->is_mount && !mount_node->child);
    cleanup();
}
static void mount_publication_is_atomic(bool managed = false)
{
    for (unsigned mode = 0; mode < 3; ++mode)
    {
        fixture(managed);
        vfs_node_t destination = child(rootdir, "destination", file_dir);
        vfs_node_t caller = vfs_open("/destination");
        assert(caller == destination && caller->refcount == 2);
        vfs_node prepared = *destination;
        char private_name[] = "unpublished-name";
        prepared.name = private_name;
        prepared.fsid = 1;
        prepared.root = destination;
        prepared.handle = &prepared;
        prepared.inode = 4242;
        prepared.visited = true;
        vfs_node_t private_child = child(nullptr, "private-child");
        private_child->parent = destination;
        private_child->root = destination;
        private_child->fsid = 1;
        prepared.child = list_alloc(private_child);
        assert(prepared.child);
        if (mode == 2)
        {
            stat_barrier_node = child(rootdir, "mutable-directory", file_dir);
            child(stat_barrier_node, "leaf");
        }

        begin_barrier(true);
        std::thread worker([mode, managed] {
            worker_lookup = true;
            if (mode == 1)
            {
                int result = vfs_mkdir("/ro/dir/not-created");
                if (managed) assert(result < 0 && vfs_last_error() == EIO);
                else expect_readonly(result);
            }
            else
            {
                vfs_node_t node = vfs_open(mode == 2 ? "/mutable-directory/leaf" : "/ro/dir/leaf");
                assert(node);
                vfs_close(node);
            }
        });
        await_barrier();
        assert(vfs_publish_readonly_mount(destination, &prepared) == -EBUSY);
        assert(destination->fsid == 0 && destination->inode == 0 && !destination->child);
        assert(destination->handle == destination && !destination->is_mount);
        release_barrier();
        worker.join();
        block_lookup = false;
        stat_barrier_node = nullptr;

        vfs_node_t other_reader = vfs_open("/destination");
        assert(vfs_publish_readonly_mount(destination, &prepared) == -EBUSY);
        vfs_close(other_reader);
        assert(vfs_publish_readonly_mount(destination, &prepared) == 0);
        assert(destination->refcount == 2 && destination->parent == rootdir);
        assert(!strcmp(destination->name, "destination") && destination->inode == 4242);
        assert(destination->handle == &prepared && destination->child == prepared.child);
        assert(destination->is_mount && destination->root == destination);
        assert(vfs_unmount("/destination") == -1 && vfs_last_error() == EBUSY);
        vfs_close(caller);
        assert(vfs_unmount("/destination") == 0);
        cleanup();
    }
}

static void managed_mutation_errors_and_modes()
{
    fixture(true);
    assert(!vfs_is_readonly(mount_node) && vfs_uses_managed_lifetime(mount_node));
    unsigned count = children(mount_node);
    int baseline = live_allocations;
    creation_error = ENOSPC;
    assert(vfs_mkdir("/ro/failed-directory/child") < 0 && vfs_last_error() == ENOSPC);
    assert(vfs_mkfile("/ro/failed-file") == -ENOSPC && vfs_last_error() == ENOSPC);
    assert(vfs_link("/ro/failed-link", "/ro/file") < 0 && vfs_last_error() == ENOSPC);
    assert(vfs_symlink("/ro/failed-symlink", "/ro/file") < 0 && vfs_last_error() == ENOSPC);
    assert(children(mount_node) == count && live_allocations == baseline);
    assert(!vfs_open("/ro/failed-directory") && !vfs_open("/ro/failed-file"));

    for (bool directory : {false, true})
    {
        for (int allocation = 0; allocation < 16; ++allocation)
        {
            fail_allocation = allocation;
            int result = directory ? vfs_mkdir("/ro/no-memory") : vfs_mkfile("/ro/no-memory");
            fail_allocation = -1;
            assert(result < 0);
            assert(children(mount_node) == count && live_allocations == baseline);
            assert(!vfs_open("/ro/no-memory"));
        }
    }

    vfs_node_t file = vfs_open("/ro/file");
    assert(file);
    stat_clears_error = true;
    write_error = ENOSPC;
    char data[4] = {};
    assert(vfs_write(file, data, 0, sizeof(data)) == size_t(-1) && vfs_last_error() == ENOSPC);
    resize_error = EFBIG;
    assert(vfs_resize(file, 99999) == -EFBIG && vfs_last_error() == EFBIG && file->size == 4);
    assert(vfs_resize_fast(file, 99999) == -EFBIG && vfs_last_error() == EFBIG && file->size == 4);
    stat_clears_error = false;
    resize_error = write_error = 0;
    assert(vfs_write(file, data, 0, sizeof(data)) == sizeof(data));
    vfs_close(file);

    creation_error = 0;
    expected_mode = 0100600;
    expected_owner = 123;
    expected_group = 456;
    assert(vfs_mkfile_mode("/ro/private-file", 0600, 123, 456) == 0);
    file = vfs_open("/ro/private-file");
    assert(file && file->mode == expected_mode && file->owner == 123 && file->group == 456);
    vfs_close(file);
    unsigned before = mutations;
    assert(vfs_mkfile("/ro/private-file") == -EEXIST && mutations == before);
    expected_mode = 0040700;
    assert(vfs_mkdir_mode("/ro/private-directory", 0700, 123, 456) == 0);
    vfs_node_t directory = vfs_open("/ro/private-directory");
    assert(directory && directory->mode == expected_mode && directory->owner == 123 && directory->group == 456);
    vfs_close(directory);
    expected_mode = 0;
    expected_owner = expected_group = 0;
    assert(vfs_mkfile("/ro/default-file") == 0);
    assert(vfs_mkdir("/ro/default-directory") == 0);
    assert(vfs_unmount("/ro") == 0);
    cleanup();
}

static vfs_node_t pinned_link_source;
static int link_original_source(void *, vfs_node_t source, vfs_node_t created)
{
    assert(source == pinned_link_source && source->refcount == 2);
    // Replace the path after VFS authorization. The backend must still receive
    // the original retained inode and must not reopen the replacement path.
    checked_free(source->name);
    source->name = checked_strdup("moved-source");
    vfs_node_t replacement = child(mount_node, "file", file_none);
    assert(replacement != source);
    created->type = file_none | file_delete;
    created->size = source->size;
    created->inode = source->inode;
    return 0;
}

static void managed_hardlink_uses_authorized_pinned_source()
{
    fixture(true);
    pinned_link_source = vfs_child_find(mount_node, "file");
    assert(pinned_link_source && pinned_link_source->refcount == 1);
    vfs_set_link_node(1, link_original_source);
    assert(vfs_link("/ro/new-hardlink", "/ro/file") == 0);
    vfs_node_t created = vfs_child_find(mount_node, "new-hardlink");
    assert(created && !created->linkto && !(created->type & file_delete));
    assert(pinned_link_source->refcount == 1 && vfs_child_find(mount_node, "file") != pinned_link_source);
    vfs_set_link_node(1, nullptr);
    assert(vfs_unmount("/ro") == 0);
    cleanup();
}

static void managed_pending_creation_is_hidden()
{
    for (bool directory : {false, true})
    {
        fixture(true);
        unsigned before = children(mount_node);
        entered = released = false;
        block_lookup = block_teardown = false;
        block_creation = true;
        std::thread worker([directory] {
            int result = directory ? vfs_mkdir("/ro/in-progress") : vfs_mkfile("/ro/in-progress");
            assert(result < 0 && vfs_last_error() == EIO);
        });
        await_barrier();
        assert(children(mount_node) == before + 1 && !vfs_open("/ro/in-progress"));
        assert(vfs_mkfile("/ro/in-progress") == -EBUSY && vfs_last_error() == EBUSY);
        assert(vfs_unmount("/ro") == -1 && vfs_last_error() == EBUSY);
        release_barrier();
        worker.join();
        block_creation = false;
        assert(children(mount_node) == before && !vfs_open("/ro/in-progress"));
        assert(vfs_unmount("/ro") == 0);
        cleanup();
    }
}

static void managed_same_name_creators_wait_for_publication()
{
    fixture(true);
    creation_error = 0;
    entered = released = false;
    block_creation = true;
    block_creation_name = "a";
    task first_task, second_task, other_tasks[8];
    std::atomic<bool> duplicate_done{false};
    std::atomic<unsigned> other_done{0};
    unsigned waits_before = creation_mutex_waits;
    int first_result = -1, duplicate_result = 0;
    std::thread first([&] {
        current = &first_task;
        first_result = vfs_mkfile("/ro/a");
        current = nullptr;
    });
    await_barrier();
    assert(!vfs_open("/ro/a")); // Still hidden while its backend is paused.
    std::thread duplicate([&] {
        current = &second_task;
        duplicate_result = vfs_mkfile("/ro/a");
        duplicate_done = true;
        current = nullptr;
    });
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!duplicate_done && creation_mutex_waits == waits_before && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    bool waited = !duplicate_done && creation_mutex_waits > waits_before;
    std::thread others[8];
    for (unsigned i = 0; i < 8; ++i)
        others[i] = std::thread([&, i] {
            current = &other_tasks[i];
            std::string path = "/ro/b" + std::to_string(i);
            assert(vfs_mkfile(path.c_str()) == 0);
            ++other_done;
            current = nullptr;
        });
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!other_done && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    bool parallel = other_done != 0 && !duplicate_done;
    release_barrier();
    first.join();
    duplicate.join();
    for (auto &worker : others) worker.join();
    assert(waited && parallel && first_result == 0 && duplicate_result == -EEXIST);
    block_creation = false;
    assert(vfs_unmount("/ro") == 0);
    cleanup();
}

static void managed_prepare_unmount_is_fallible()
{
    fixture(true);
    ext4_fixture_fsid = mount_node->fsid;
    ext4_mapping_unmount_error = -EBUSY;
    assert(vfs_unmount("/ro") < 0 && vfs_last_error() == EBUSY && mount_node->is_mount);
    ext4_mapping_unmount_error = 0;
    ext4_fixture_fsid = -1;
    vfs_set_prepare_unmount(1, prepare_unmount);
    unsigned before_unmounts = unmounts, before_preparations = preparations;
    unsigned count = children(mount_node);
    vfs_node_t file = vfs_open("/ro/dir/leaf");
    assert(file && vfs_unmount("/ro") < 0 && vfs_last_error() == EBUSY);
    assert(preparations == before_preparations);
    vfs_close(file);
    prepare_error = EIO;
    assert(vfs_unmount("/ro") == -EIO && vfs_last_error() == EIO);
    assert(children(mount_node) == count && mount_node->is_mount && unmounts == before_unmounts);
    file = vfs_open("/ro/dir/leaf");
    assert(file);
    vfs_close(file);

    entered = released = false;
    block_prepare = true;
    block_lookup = block_teardown = false;
    std::thread worker([] { assert(vfs_unmount("/ro") == -EIO && vfs_last_error() == EIO); });
    await_barrier();
    assert(children(mount_node) == count && unmounts == before_unmounts);
    assert(!vfs_open("/ro") && !vfs_open("/ro/dir/leaf"));
    assert(vfs_mkfile("/ro/not-created") < 0 && vfs_last_error() == EBUSY);
    release_barrier();
    worker.join();
    block_prepare = false;
    file = vfs_open("/ro/dir/leaf");
    assert(file);
    vfs_close(file);
    prepare_error = 0;
    assert(vfs_unmount("/ro") == 0 && unmounts == before_unmounts + 1);
    cleanup();
}

static void managed_symlinks_dispatch_and_delete_outside_lock()
{
    fixture(true);
    vfs_node_t link = vfs_open_no_follow("/ro/link");
    assert(link && link->linkname && !link->linkto);
    unsigned before = mutations;
    rename_error = EIO;
    assert(vfs_rename(link, "/ro/renamed-link") == -EIO && vfs_last_error() == EIO);
    assert(mutations == before + 1 && !strcmp(link->name, "link"));
    erase_error = EOPNOTSUPP;
    assert(vfs_delete(link) == -EOPNOTSUPP && vfs_last_error() == EOPNOTSUPP);
    assert(mutations == before + 2 && vfs_child_find(mount_node, "link") == link && !(link->type & file_delete));

    vfs_node_t parent = vfs_open("/ro");
    vfs_node_t file = vfs_open("/ro/file");
    assert(parent && file);
    unsigned parent_references = parent->refcount;
    erase_error = 0;
    assert(vfs_delete(file) == 0 && !vfs_child_find(mount_node, "file"));
    assert(parent->refcount == parent_references);
    vfs_close(parent);
    assert(vfs_unmount("/ro") == 0);
    cleanup();
}

static void endpoint_duplicate_and_concurrent_close()
{
    static pipe_specific_t endpoint;
    vfs_callback callbacks = {};
    callbacks.dup = [](vfs_node_t node) {
        assert(!held_locks && node->handle == &endpoint && node->refcount == 2);
        ++endpoint_opens;
        return node;
    };
    callbacks.close = [](void *handle) {
        assert(!held_locks && handle == &endpoint);
        if (++endpoint_closes == 1) pause_at_barrier();
    };
    fs_callbacks[2] = &callbacks;

    struct Case { unsigned kind; bool write; };
    const Case cases[] = {{file_pipe, false}, {file_pipe, true}, {file_ptmx, false}, {file_pts, false}};
    for (auto [kind, write] : cases)
    {
        const int baseline = live_allocations;
        pipe_info_t pipe = {};
        endpoint = {write, &pipe};
        int &descriptors = write ? pipe.write_fds : pipe.read_fds;
        descriptors = 1;
        vfs_node_t node = child(nullptr, "endpoint", kind);
        node->fsid = 2;
        node->handle = &endpoint;
        fd_file_handle source = {node, 0, 5, 0};
        endpoint_opens = endpoint_closes = 0;

        node->refcount = UINT32_MAX;
        assert(!fd_dup(&source) && vfs_last_error() == EOVERFLOW);
        assert(node->refcount == UINT32_MAX && descriptors == 1 && !endpoint_opens && !endpoint_closes);
        assert(live_allocations == baseline + 2); // vnode and name
        node->refcount = 1;
        dup_reached_lock = false;
        observe_dup_lock = true;
        fd_file_handle *copy = fd_dup(&source);
        observe_dup_lock = false;
        assert(dup_reached_lock && copy && copy->node == node && node->refcount == 2);
        if (kind == file_pipe)
            assert(!endpoint_opens && descriptors == 2 && (write ? pipe.read_fds : pipe.write_fds) == 0);
        else
            assert(endpoint_opens == 1 && descriptors == 1);

        // A is inside the endpoint callback when B closes its duplicate.
        // B must return without reclaiming either allocation out from under A.
        begin_barrier(true);
        std::thread first([&] { assert(vfs_close(source.node) == 0); });
        await_barrier();
        assert(fd_retire_handle(copy) == 0 && endpoint_closes == 2);
        assert(live_allocations == baseline + 2);
        assert(node->refcount == 1 && node->handle == &endpoint);
        release_barrier();
        first.join();
        assert(endpoint_closes == 2 && live_allocations == baseline);
    }
    fs_callbacks[2] = nullptr;
}

static void managed_fd_dup_serializes_with_close_and_teardown()
{
    fixture(true);
    vfs_node_t file = vfs_open("/ro/file");
    assert(file && file->refcount == 2);
    fd_file_handle source = {file, 13, 5, 2};
    fail_allocation = 0;
    assert(!fd_dup(&source) && vfs_last_error() == ENOMEM && file->refcount == 2);
    fail_allocation = -1;

    // The real fd_dup must reach the same lock as close before changing the
    // managed reference count. An unlocked increment would finish while this
    // test still holds the lock, making the regression deterministic.
    dup_reached_lock = false;
    std::atomic<bool> begin{false}, finished{false};
    fd_file_handle *duplicate = nullptr;
    std::thread worker([&] {
        while (!begin) std::this_thread::yield();
        observe_dup_lock = true;
        duplicate = fd_dup(&source);
        observe_dup_lock = false;
        finished = true;
    });
    vfs_child_lock();
    begin = true;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!dup_reached_lock && !finished && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    bool serialized = dup_reached_lock && !finished && file->refcount == 2;
    vfs_child_unlock();
    worker.join();
    assert(serialized && duplicate && duplicate->node == file && duplicate->offset == 13 &&
           duplicate->fd == 5 && duplicate->flags == 2 && file->refcount == 3);

    // Retain a valid source FD throughout the stress run; FD-table publication
    // and a concurrent close of that exact source handle are separate concerns.
    std::thread users[4];
    for (auto &user : users)
    {
        user = std::thread([&] {
            for (unsigned iteration = 0; iteration < 2000; ++iteration)
            {
                fd_file_handle *copy = fd_dup(&source);
                assert(copy && copy->node == file);
                vfs_close(copy->node);
                checked_free(copy);
            }
        });
    }
    for (auto &user : users) user.join();
    assert(file->refcount == 3);
    vfs_close(file); // Drop the original FD; the duplicated FD still pins it.
    assert(file->refcount == 2 && vfs_unmount("/ro") == -1 && vfs_last_error() == EBUSY);
    vfs_close(duplicate->node);
    checked_free(duplicate);
    assert(vfs_unmount("/ro") == 0);
    cleanup();
}

static uint64_t path_argument(const char *path) { return reinterpret_cast<uint64_t>(path); }

static void owned_delete_and_unlink_syscalls_consume_rejected_references()
{
    fixture();
    vfs_node_t file = vfs_open("/ro/file");
    assert(file && file->refcount == 2);
    // The legacy API keeps its existing early-rejection ownership contract.
    assert(vfs_delete(file) < 0 && vfs_last_error() == EROFS && file->refcount == 2);
    vfs_close(file);
    assert(int64_t(sys_unlink(path_argument("/ro/file"), 0)) == -EROFS);
    assert(file->refcount == 1 && mount_node->refcount == 1);
    assert(vfs_unmount("/ro") == 0);
    cleanup();

    fixture(true);
    file = vfs_child_find(mount_node, "file");
    deny_remove = true;
    assert(int64_t(sys_unlink(path_argument("/ro/file"), 0)) == -EACCES);
    deny_remove = false;
    assert(file->refcount == 1 && mount_node->refcount == 1);
    vfs_node_t directory = vfs_child_find(mount_node, "dir");
    assert(int64_t(sys_rmdir(path_argument("/ro/dir"), 0)) == -ENOTEMPTY);
    assert(directory->refcount == 1 && directory->child && mount_node->refcount == 1);
    assert(int64_t(sys_rmdir(path_argument("/ro"), 0)) == -EBUSY && mount_node->refcount == 1);

    file = vfs_open("/ro/file");
    vfs_child_lock(); file->type |= file_delete; vfs_child_unlock();
    assert(vfs_delete_owned(file) < 0 && vfs_last_error() == EBUSY && file->refcount == 1);
    vfs_child_lock(); file->type &= ~file_delete; vfs_child_unlock();
    erase_error = EIO;
    assert(int64_t(sys_unlinkat(uint64_t(-100), path_argument("/ro/file"))) == -EIO);
    assert(file->refcount == 1 && file->handle && mount_node->refcount == 1);
    erase_error = 0;
    assert(sys_unlink(path_argument("/ro/file"), 0) == 0 && !vfs_child_find(mount_node, "file"));
    child(mount_node, "at-file");
    assert(sys_unlinkat(uint64_t(-100), path_argument("/ro/at-file")) == 0 &&
           !vfs_child_find(mount_node, "at-file"));
    child(mount_node, "empty-directory", file_dir);
    assert(sys_rmdir(path_argument("/ro/empty-directory"), 0) == 0 &&
           !vfs_child_find(mount_node, "empty-directory"));
    assert(mount_node->refcount == 1 && vfs_unmount("/ro") == 0);
    cleanup();
}

static std::atomic<unsigned> finalized_nodes{0};
static int finalization_error;

static int finalize_unlinked(void *, vfs_node_t node)
{
    assert(!held_locks);
    if (!(node->type & file_unlinked)) return 0;
    assert(node->refcount == 0 && !node->parent);
    assert((node->type & (file_delete | file_unlinked)) == (file_delete | file_unlinked));
    ++finalized_nodes;
    return finalization_error;
}

static void retained_unlinked_names_and_last_close()
{
    fixture(true);
    erase_error = creation_error = 0;
    finalized_nodes = 0;
    finalization_error = 0;
    vfs_set_unlinked_lifetime(1, true);
    vfs_set_finalize_node(1, finalize_unlinked);
    vfs_node_t caller = vfs_open("/ro/file");
    vfs_node_t first = vfs_open("/ro/file");
    vfs_node_t second = vfs_open("/ro/file");
    assert(caller == first && first == second && caller->refcount == 4);
    assert(vfs_delete_owned(caller) == 0);
    assert(!vfs_open("/ro/file") && first->refcount == 2 && first->parent == mount_node);
    assert(mount_node->refcount == 2 && !finalized_nodes);
    char *path = vfs_get_fullpath(first);
    assert(path && !strcmp(path, "/ro/file"));
    checked_free(path);
    assert(vfs_unmount("/ro") < 0 && vfs_last_error() == EBUSY);
    assert(vfs_mkfile("/ro/file") == 0);
    vfs_node_t replacement = vfs_open("/ro/file");
    assert(replacement && replacement != first);
    assert(vfs_delete_owned(replacement) == 0 && finalized_nodes == 1 && mount_node->refcount == 2);

    char *renamed = checked_strdup("renamed");
    vfs_child_lock();
    char *old_name = mount_node->name;
    mount_node->name = renamed;
    vfs_child_unlock();
    checked_free(old_name);
    path = vfs_get_fullpath(second);
    assert(path && !strcmp(path, "/renamed/file"));
    checked_free(path);
    assert(vfs_close(first) == 0 && finalized_nodes == 1);
    finalization_error = -EIO;
    assert(vfs_close(second) == -EIO && vfs_last_error() == EIO && finalized_nodes == 2);
    finalization_error = 0;
    assert(mount_node->refcount == 1 && vfs_unmount("/renamed") == 0);
    cleanup();
}

static void simultaneous_final_closes_finalize_once()
{
    fixture(true);
    erase_error = 0;
    finalized_nodes = 0;
    finalization_error = 0;
    vfs_set_unlinked_lifetime(1, true);
    vfs_set_finalize_node(1, finalize_unlinked);
    vfs_node_t caller = vfs_open("/ro/file");
    constexpr unsigned count = 16;
    vfs_node_t opened[count];
    for (auto &node : opened) node = vfs_open("/ro/file");
    assert(vfs_delete_owned(caller) == 0 && opened[0]->refcount == count);
    std::atomic<bool> start{false};
    std::thread closers[count];
    for (unsigned i = 0; i < count; ++i)
        closers[i] = std::thread([&, i] { while (!start) std::this_thread::yield(); assert(vfs_close(opened[i]) == 0); });
    start = true;
    for (auto &thread : closers) thread.join();
    assert(finalized_nodes == 1 && mount_node->refcount == 1);
    assert(vfs_unmount("/ro") == 0);
    cleanup();
}

static void path_snapshot_allocation_errors_and_parent_cycle()
{
    fixture(true);
    vfs_node_t file = vfs_open("/ro/file");
    fail_allocation = 0;
    assert(!vfs_get_fullpath(file) && vfs_last_error() == ENOMEM);
    fail_allocation = -1;
    vfs_child_lock();
    vfs_node_t parent = mount_node->parent;
    mount_node->parent = file;
    vfs_child_unlock();
    assert(!vfs_get_fullpath(file) && vfs_last_error() == ELOOP);
    vfs_child_lock();
    mount_node->parent = parent;
    vfs_child_unlock();
    vfs_close(file);
    assert(vfs_unmount("/ro") == 0);
    cleanup();
}

static bool block_canonical;

static int canonical_name(vfs_node_t directory, const char *name, char *output, size_t capacity)
{
    assert(!held_locks && readonly_traversals[directory->fsid]);
    const char *canonical = !strcmp(name, "FiLe") || !strcmp(name, "file") ? "file" :
                            !strcmp(name, "dir") ? "dir" : nullptr;
    if (!canonical) return -ENOENT;
    if (worker_lookup && block_canonical) pause_at_barrier();
    const size_t bytes = strlen(canonical) + 1;
    assert(capacity >= bytes);
    memcpy(output, canonical, bytes);
    return 0;
}

static void canonical_lookup_keeps_references_and_backend_work_outside_locks()
{
    fixture();
    vfs_set_name_lookup(1, canonical_name);
    vfs_node_t expected = vfs_child_find(mount_node, "file");
    vfs_node_t file = vfs_open("/ro/FiLe");
    assert(file && file == expected && file->refcount == 2);
    assert(vfs_unmount("/ro") != 0 && vfs_last_error() == EBUSY);
    assert(vfs_close(file) == 0);
    assert(!vfs_open("/ro/MISSING") && vfs_last_error() == ENOENT);
    entered = released = false;
    block_canonical = true;
    std::thread worker([expected] {
        worker_lookup = true;
        vfs_node_t opened = vfs_open("/ro/FiLe");
        assert(opened == expected);
        assert(vfs_close(opened) == 0);
    });
    await_barrier();
    assert(vfs_unmount("/ro") != 0 && vfs_last_error() == EBUSY);
    assert(vfs_child_find(mount_node, "file") == expected);
    release_barrier();
    worker.join();
    block_canonical = false;
    vfs_set_name_lookup(1, nullptr);
    cleanup();
}

static int pause_retiring_directory(void *, vfs_node_t node)
{
    if (!strcmp(node->name, "dir")) pause_at_barrier();
    return 0;
}

static void canonical_lookup_ignores_unrelated_subtree_retirement()
{
    fixture();
    vfs_set_name_lookup(1, canonical_name);
    vfs_set_finalize_node(1, pause_retiring_directory);
    auto *retiring = vfs_child_find(mount_node, "dir");
    auto *expected = vfs_child_find(mount_node, "file");
    assert(retiring && expected);
    entered = released = false;
    std::thread worker([retiring] { assert(vfs_prune_child(mount_node, retiring, 0, false) == 0); });
    await_barrier();
    auto *opened = vfs_open("/ro/FiLe");
    assert(opened == expected && vfs_close(opened) == 0);
    assert(!vfs_open("/ro/dir") && vfs_last_error() == EBUSY);
    assert(vfs_mkdir("/new-directory") != 0 && vfs_last_error() == EBUSY);
    release_barrier();
    worker.join();
    assert(!vfs_open("/ro/dir") && !permissions_file_error());
    cleanup();
}

int main()
{
    tmpfs_socket_unlink_and_rebind();
    canonical_lookup_keeps_references_and_backend_work_outside_locks();
    canonical_lookup_ignores_unrelated_subtree_retirement();
    mutation_and_links();
    busy_references_and_allocation_failure();
    concurrent_lookup_and_creation();
    pending_unmount_blocks_new_entries();
    mount_publication_is_atomic();
    assert(!mutations);
    managed_mutation_errors_and_modes();
    managed_pending_creation_is_hidden();
    managed_same_name_creators_wait_for_publication();
    managed_hardlink_uses_authorized_pinned_source();
    managed_prepare_unmount_is_fallible();
    managed_symlinks_dispatch_and_delete_outside_lock();
    managed_fd_dup_serializes_with_close_and_teardown();
    endpoint_duplicate_and_concurrent_close();
    owned_delete_and_unlink_syscalls_consume_rejected_references();
    metadata_lookup_refuses_endpoints_without_open_or_close();
    retained_unlinked_names_and_last_close();
    simultaneous_final_closes_finalize_once();
    path_snapshot_allocation_errors_and_parent_cycle();
    concurrent_lookup_and_creation(true);
    pending_unmount_blocks_new_entries(true);
    mount_publication_is_atomic(true);
    assert(live_allocations == 0);
    printf("readonly and managed RW VFS mutation, lifetime, and concurrent teardown checks passed\n");
}
