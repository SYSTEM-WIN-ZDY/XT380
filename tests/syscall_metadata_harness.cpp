// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <time.h>

struct vfs_node
{
    uint32_t refcount = 1, type = 0, owner = 0, group = 0;
    uint16_t mode = 0;
    uint64_t readtime = 0, writetime = 0;
    bool native = true;
};
using vfs_node_t = vfs_node *;
constexpr uint32_t file_pipe = 0x100, file_ptmx = 0x800, file_pts = 0x1000;
static vfs_node_t rootdir;
struct fd_file_handle { vfs_node_t node; unsigned flags; };
struct lock_node { size_t index; void *data; lock_node *next; };
struct lock_queue { int lock; lock_node *head; };
struct process { lock_queue *file_open; };
using pcb_t = process *;
struct task { pcb_t parent_group; };
using tcb_t = task *;
static lock_node entry{7, nullptr, nullptr};
static lock_queue queue{0, nullptr};
static process process_state{&queue};
static task task_state{&process_state};
static int locks, last_error, callbacks, released;
static bool close_in_check, deny, fail_copy;
[[maybe_unused]] static tcb_t get_current_task() { return &task_state; }
[[maybe_unused]] static void spin_lock(int *) { ++locks; }
[[maybe_unused]] static void spin_unlock(int *) { assert(locks); --locks; }
[[maybe_unused]] static void vfs_child_lock() { ++locks; }
[[maybe_unused]] static void vfs_child_unlock() { assert(locks); --locks; }
static void vfs_close(vfs_node_t node)
{
    assert(!locks);
    if (node == rootdir) return;
    assert(node->refcount && !(node->type & (file_pipe | file_ptmx | file_pts)));
    if (!--node->refcount) { ++released; delete node; }
}
static void close_descriptor()
{
    auto *handle = static_cast<fd_file_handle *>(entry.data);
    queue.head = nullptr;
    entry.data = nullptr;
    vfs_node_t node = handle->node;
    delete handle;
    vfs_close(node);
}
static void reset()
{
    assert(!queue.head && !entry.data && !locks);
    entry.data = new fd_file_handle{new vfs_node, O_RDWR};
    queue.head = &entry;
    close_in_check = deny = fail_copy = false;
    last_error = 0;
}
constexpr int IME_FILE_WRITE = 1;
static bool vfs_check_access(vfs_node_t node, const char *, int)
{
    assert(!locks && (node == rootdir || node->refcount >= 2));
    if (close_in_check) { close_in_check = false; close_descriptor(); }
    if (deny) { last_error = EACCES; return false; }
    return true;
}
static int vfs_last_error() { return last_error; }
static bool ext4fs_owns_node(vfs_node_t node) { return node->native; }
static int ext4fs_chmod(vfs_node_t node, uint16_t mode)
{
    assert(!locks && node->refcount);
    ++callbacks; node->mode = mode; return 0;
}
static int ext4fs_chown(vfs_node_t node, uint32_t owner, uint32_t group)
{
    assert(!locks && node->refcount);
    ++callbacks; node->owner = owner; node->group = group; return 0;
}
static int ext4fs_utimens(vfs_node_t node, const timespec *)
{
    assert(!locks && node->refcount); ++callbacks; return 0;
}
static void *current_user_pagedir() { return nullptr; }
static bool user_range_mapped(void *, const void *pointer, size_t) { return uintptr_t(pointer) >= 4096; }
static bool copy_from_user_pagedir(void *, void *out, const void *in, size_t bytes)
{
    assert(!locks); if (fail_copy) return false; memcpy(out, in, bytes); return true;
}
constexpr size_t USER_PATH_MAX = 4096;
static int copy_string_from_user(char **out, const char *in, size_t)
{
    if (uintptr_t(in) < 4096) return -EFAULT;
    *out = strdup(in); return *out ? 0 : -ENOMEM;
}
static char *at_resolve_pathname(int, const char *path) { return strdup(path); }
static vfs_node_t vfs_open(const char *) { return nullptr; }
static vfs_node_t vfs_open_no_follow(const char *) { return nullptr; }
static uint64_t realtime_ns() { return 1000000000ULL; }
// The operation-record registry itself is exercised by test_fd_lifetime.py.
// Here the platform fixture supplies an equivalent temporary node lifetime so
// these production handler tests remain focused on metadata/user-copy policy.
class FdOperation
{
    fd_file_handle *handle_ = nullptr;
    vfs_node_t retained_ = nullptr;
public:
    int acquire(int fd)
    {
        handle_ = fd == 7 ? queue.head == &entry ? static_cast<fd_file_handle *>(entry.data) : nullptr : nullptr;
        if (!handle_ || !handle_->node) return -EBADF;
        vfs_node_t node = handle_->node;
        if (node != rootdir && !(node->type & (file_pipe | file_ptmx | file_pts)) &&
            node->refcount != uint32_t(-1)) { ++node->refcount; retained_ = node; }
        return 0;
    }
    fd_file_handle *get() const { return handle_; }
    ~FdOperation() { if (retained_) vfs_close(retained_); }
};

#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#include "metadata_production.inc"
static int64_t result(uint64_t value) { return int64_t(value); }

int main()
{
    for (unsigned operation = 0; operation < 3; ++operation)
    {
        for (bool denied : {false, true})
        {
            reset(); close_in_check = true; deny = denied;
            int before = released, calls = callbacks;
            uint64_t status = operation == 0 ? sys_fchmod(7, 0640) : operation == 1 ? sys_fchown(7, 11, 12) :
                              sys_utimensat(7, nullptr, nullptr, 0);
            assert(result(status) == (denied ? -EACCES : 0));
            assert(released == before + 1 && callbacks == calls + !denied && !locks);
        }
    }
    reset();
    assert(result(sys_fchmod(-1, 0600)) == -EBADF && result(sys_fchown(9, 1, 1)) == -EBADF);
    auto *handle = static_cast<fd_file_handle *>(entry.data);
    handle->flags = O_PATH;
    assert(result(sys_fchmod(7, 0600)) == -EBADF && result(sys_fchown(7, 1, 1)) == -EBADF);
    assert(result(sys_utimensat(7, nullptr, nullptr, 0)) == -EBADF);
    char empty_path[] = "";
    assert(!sys_utimensat(7, empty_path, nullptr, AT_EMPTY_PATH));
    assert(handle->node->refcount == 1);
    handle->flags = O_RDWR;
    for (uint32_t kind : {file_pipe, file_ptmx, file_pts})
    {
        handle->node->type = kind;
        assert(result(sys_fchmod(7, 0600)) == -EOPNOTSUPP);
        assert(result(sys_fchown(7, 1, 1)) == -EOPNOTSUPP);
        assert(result(sys_utimensat(7, nullptr, nullptr, 0)) == -EOPNOTSUPP);
        assert(handle->node->refcount == 1);
    }
    handle->node->type = 0;
    handle->node->refcount = uint32_t(-1);
    assert(result(sys_fchmod(7, 0600)) == -EOVERFLOW);
    assert(handle->node->refcount == uint32_t(-1));
    handle->node->refcount = 1;
    timespec times[2]{};
    fail_copy = true;
    assert(result(sys_utimensat(7, nullptr, times, 0)) == -EFAULT && handle->node->refcount == 1);
    fail_copy = false;
    rootdir = handle->node;
    assert(!sys_fchmod(7, 0600) && rootdir->refcount == 1);
    rootdir = nullptr;
    close_descriptor();
    puts("Metadata FD handlers: close retention, permission denial, O_PATH, endpoints, root and overflow passed");
}
