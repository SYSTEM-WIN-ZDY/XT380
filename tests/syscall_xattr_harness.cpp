// SPDX-License-Identifier: Apache-2.0
// Compile production syscall/VFS bodies with observable user-copy and lifetime dependencies.
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <string>
#include <vector>

struct vfs_node { uint16_t fsid; uint32_t refcount; bool readonly; uint32_t type = 0; };
using vfs_node_t = vfs_node *;
static vfs_node file{1, 1, false}, symbolic{1, 1, false}, legacy{2, 1, false};
static vfs_node_t rootdir;
static int last_error, locks, callbacks, endpoint_closes, metadata_lookups;
static bool deny, close_during_callback;
constexpr int IME_FILE_READ = 1, IME_FILE_WRITE = 2;
constexpr uint32_t file_pipe = 0x100, file_ptmx = 0x800, file_pts = 0x1000;
static void permissions_set_file_error(int error) { last_error = error; }
static int permissions_file_error() { return last_error; }
static int vfs_last_error() { return last_error ? last_error : EIO; }
static bool vfs_check_access(vfs_node_t node, const char *, int access)
{
    if (deny) { last_error = EACCES; return false; }
    if (node->readonly && access == IME_FILE_WRITE) { last_error = EROFS; return false; }
    return true;
}
[[maybe_unused]] static void spin_lock(int *) { ++locks; }
[[maybe_unused]] static void spin_unlock(int *) { assert(locks > 0); --locks; }
[[maybe_unused]] static void vfs_child_lock() { ++locks; }
[[maybe_unused]] static void vfs_child_unlock() { assert(locks > 0); --locks; }
struct fd_file_handle { vfs_node_t node; unsigned flags; };
struct lock_node { size_t index; void *data; lock_node *next; };
struct lock_queue { int lock; lock_node *head; };
struct page_directory_t {};
struct process { page_directory_t *pagedir; lock_queue *file_open; };
using pcb_t = process *;
struct task { pcb_t parent_group; };
using tcb_t = task *;
static fd_file_handle descriptor{&file, O_RDWR};
static lock_node entry{7, &descriptor, nullptr};
static lock_queue descriptors{0, &entry};
static process process_state{nullptr, &descriptors};
static task task_state{&process_state};
static tcb_t get_current_task() { return &task_state; }
static bool copy_from_user_pagedir(page_directory_t *, void *out, const void *in, size_t size)
{
    assert(!locks);
    if (uintptr_t(in) < 4096) return false;
    std::memcpy(out, in, size);
    return true;
}
static bool copy_to_user_pagedir(page_directory_t *, void *out, const void *in, size_t size)
{
    assert(!locks);
    if (uintptr_t(out) < 4096) return false;
    std::memcpy(out, in, size);
    return true;
}
static char *vfs_cwd_path_build(const char *path) { return strdup(path); }
static vfs_node_t lookup(const char *path, bool follow)
{
    last_error = 0;
    vfs_node_t node = !strcmp(path, "/file") ? &file : !strcmp(path, "/legacy") ? &legacy :
                      !strcmp(path, "/sym") ? follow ? &file : &symbolic : nullptr;
    if (node) ++node->refcount;
    return node;
}
static vfs_node_t vfs_open_metadata(const char *path, bool follow)
{
    ++metadata_lookups;
    vfs_node_t node = lookup(path, follow);
    if (node && (node->type & (file_pipe | file_ptmx | file_pts)))
    {
        --node->refcount; // Production lookup rejects before pinning/opening.
        last_error = EOPNOTSUPP;
        return nullptr;
    }
    return node;
}
static void vfs_close(vfs_node_t node)
{
    assert(node->refcount > 1);
    if (node->type & (file_pipe | file_ptmx | file_pts)) ++endpoint_closes;
    --node->refcount;
}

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
        handle_ = fd == 7 ? descriptors.head == &entry ? static_cast<fd_file_handle *>(entry.data) : nullptr : nullptr;
        if (!handle_ || !handle_->node) return -EBADF;
        vfs_node_t node = handle_->node;
        if (node != rootdir && !(node->type & (file_pipe | file_ptmx | file_pts)) &&
            node->refcount != uint32_t(-1)) { ++node->refcount; retained_ = node; }
        return 0;
    }
    fd_file_handle *get() const { return handle_; }
    ~FdOperation() { if (retained_) vfs_close(retained_); }
};

#include "vfs_xattr_api.inc"
#include "vfs_xattr_production.inc"
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#include "syscall_xattr_production.inc"

static std::map<std::pair<vfs_node_t, std::string>, std::vector<unsigned char>> values;
static void called(vfs_node_t node)
{
    assert(!locks && node->refcount > 1);
    ++callbacks;
    if (close_during_callback)
    {
        // A concurrent close may release the descriptor's node reference once
        // the syscall drops the queue lock. Its own retained reference survives.
        assert(node->refcount == 3);
        descriptors.head = nullptr;
        vfs_close(node);
        close_during_callback = false;
    }
}
static int backend_get(vfs_node_t node, const char *name, void *out, size_t cap, size_t *required)
{
    called(node);
    auto found = values.find({node, name});
    if (found == values.end()) return -ENODATA;
    *required = found->second.size();
    if (cap && cap < *required) return -ERANGE;
    if (cap && *required) memcpy(out, found->second.data(), *required);
    return 0;
}
static int backend_list(vfs_node_t node, char *out, size_t cap, size_t *required)
{
    called(node);
    std::string names;
    for (const auto &item : values) if (item.first.first == node) names += item.first.second + '\0';
    *required = names.size();
    if (cap && cap < *required) return -ERANGE;
    if (cap && *required) memcpy(out, names.data(), *required);
    return 0;
}
static int backend_set(vfs_node_t node, const char *name, const void *data, size_t size, unsigned flags)
{
    called(node);
    auto key = std::make_pair(node, std::string(name));
    bool exists = values.find(key) != values.end();
    if (flags == 1 && exists) return -EEXIST;
    if (flags == 2 && !exists) return -ENODATA;
    values[key] = size ? std::vector<unsigned char>((const unsigned char *)data,
                                                  (const unsigned char *)data + size) : std::vector<unsigned char>();
    return 0;
}
static int backend_remove(vfs_node_t node, const char *name)
{
    called(node);
    return values.erase({node, name}) ? 0 : -ENODATA;
}
static int64_t result(uint64_t value) { return int64_t(value); }

int main()
{
    vfs_xattr_ops ops{backend_get, backend_list, backend_set, backend_remove};
    vfs_set_xattr_ops(1, &ops);
    const unsigned char binary[] = {0, 0xff, 'x'};
    unsigned char readback[8] = {};
    assert(!sys_setxattr("/file", "user.binary", binary, sizeof(binary), 1));
    assert(result(sys_getxattr("/file", "user.binary", nullptr, 0)) == 3);
    assert(result(sys_fgetxattr(7, "user.binary", readback, sizeof(readback))) == 3);
    assert(!memcmp(readback, binary, sizeof(binary)));
    assert(result(sys_getxattr("/file", "user.binary", readback, 2)) == -ERANGE);
    assert(result(sys_getxattr("/file", "user.binary", (void *)1, 3)) == -EFAULT);
    assert(result(sys_setxattr("/file", "user.binary", binary, 3, 1)) == -EEXIST);
    assert(result(sys_fsetxattr(7, "user.missing", binary, 3, 2)) == -ENODATA);
    assert(result(sys_fsetxattr(7, "user.bad", (void *)1, 3, 0)) == -EFAULT);
    assert(result(sys_fsetxattr(7, "user.bad", binary, 3, 3)) == -EINVAL);
    assert(result(sys_fsetxattr(7, "user.bad", binary, 65537, 0)) == -E2BIG);
    assert(result(sys_fgetxattr(-1, "user.binary", nullptr, 0)) == -EBADF);
    descriptor.flags = O_PATH;
    assert(result(sys_fgetxattr(7, "user.binary", nullptr, 0)) == -EBADF);
    descriptor.flags = O_RDWR;
    for (uint32_t kind : {file_pipe, file_ptmx, file_pts})
    {
        file.type = kind;
        int before = callbacks;
        assert(result(sys_fgetxattr(7, "user.binary", nullptr, 0)) == -EOPNOTSUPP);
        assert(result(sys_getxattr("/file", "user.binary", nullptr, 0)) == -EOPNOTSUPP);
        assert(result(sys_lgetxattr("/file", "user.binary", nullptr, 0)) == -EOPNOTSUPP);
        assert(result(sys_listxattr("/sym", nullptr, 0)) == -EOPNOTSUPP);
        assert(result(sys_setxattr("/file", "user.binary", binary, 3, 0)) == -EOPNOTSUPP);
        assert(result(sys_removexattr("/file", "user.binary")) == -EOPNOTSUPP);
        assert(file.refcount == 1 && callbacks == before && !endpoint_closes);
    }
    file.type = 0;
    assert(!sys_lsetxattr("/sym", "user.nofollow", nullptr, 0, 0));
    assert(!sys_lgetxattr("/sym", "user.nofollow", nullptr, 0));
    assert(result(sys_getxattr("/sym", "user.nofollow", nullptr, 0)) == -ENODATA);
    char names[256];
    assert(result(sys_listxattr("/file", names, sizeof(names))) == 12 && !strcmp(names, "user.binary"));
    assert(result(sys_llistxattr("/sym", names, sizeof(names))) == 14 && !strcmp(names, "user.nofollow"));
    assert(result(sys_flistxattr(7, nullptr, 0)) == 12);
    assert(!sys_lremovexattr("/sym", "user.nofollow"));
    assert(!sys_fremovexattr(7, "user.binary"));
    assert(result(sys_removexattr("/file", "user.binary")) == -ENODATA);
    assert(result(sys_listxattr("/legacy", nullptr, 0)) == -EOPNOTSUPP);
    assert(result(sys_listxattr("/missing", nullptr, 0)) == -ENOENT);
    assert(result(sys_getxattr((const char *)1, "user.bad", nullptr, 0)) == -EFAULT);
    assert(result(sys_getxattr("/file", (const char *)1, nullptr, 0)) == -EFAULT);
    int before = callbacks;
    deny = true;
    assert(result(sys_setxattr("/file", "user.deny", binary, 3, 0)) == -EACCES);
    assert(result(sys_listxattr("/file", nullptr, 0)) == -EACCES);
    deny = false;
    file.readonly = true;
    assert(result(sys_setxattr("/file", "user.readonly", binary, 3, 0)) == -EROFS);
    file.readonly = false;
    assert(callbacks == before);
    ++file.refcount; // open descriptor ownership, separate from cached node.
    close_during_callback = true;
    assert(!sys_fsetxattr(7, "user.retained", binary, 3, 0));
    assert(file.refcount == 1 && symbolic.refcount == 1 && legacy.refcount == 1 && !locks && metadata_lookups);
    puts("All 12 xattr syscalls: binary/empty/size/errors/nofollow/permission/FD close retention passed");
}
