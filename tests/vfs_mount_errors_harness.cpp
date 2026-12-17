// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstddef>

using errno_t = int;
struct vfs_node { int type = 1, fsid = 0; bool is_mount = false; vfs_node *root = nullptr; };
using vfs_node_t = vfs_node *;
struct Callback { int (*mount)(const char *, vfs_node_t); };
static Callback first, second, last;
static Callback *fs_callbacks[] = {nullptr, &first, &second, &last};
static bool fs_reject_overmount[256];
static int fs_nextid = 4, error_code, entered, lock_depth;
static bool access = true;
constexpr int IME_FILE_MOUNT = 1, file_dir = 1, VFS_STATUS_SUCCESS = 0, VFS_STATUS_FAILED = -1;
static bool vfs_check_access(vfs_node_t, const char *, int)
{
    if (!access) error_code = EACCES;
    return access;
}
static void permissions_clear_file_error() { error_code = 0; }
static int permissions_file_error() { return error_code; }
static void permissions_set_file_error(int error) { error_code = error; }
static void vfs_child_lock() { assert(!lock_depth); ++lock_depth; }
static void vfs_child_unlock() { assert(lock_depth == 1); --lock_depth; }
static int busy(const char *, vfs_node_t) { assert(!lock_depth); ++entered; error_code = 0; return -EBUSY; }
static int no_memory(const char *, vfs_node_t) { ++entered; error_code = 0; return -ENOMEM; }
static int reject(const char *, vfs_node_t) { ++entered; error_code = 0; return -EINVAL; }
static int legacy(const char *, vfs_node_t) { ++entered; error_code = 0; return -1; }
static int legacy_io(const char *, vfs_node_t) { ++entered; error_code = EIO; return -1; }
static int unsupported(const char *, vfs_node_t) { ++entered; error_code = 0; return -EOPNOTSUPP; }
static int success(const char *, vfs_node_t) { ++entered; return 0; }
#include "mount.inc"

int main()
{
    vfs_node node;
    first.mount = busy; second.mount = reject; last.mount = legacy;
    assert(vfs_mount("/block", &node) == -1 && error_code == EBUSY && entered == 3 && !node.is_mount);
    first.mount = reject; second.mount = no_memory;
    assert(vfs_mount("/block", &node) == -1 && error_code == ENOMEM);
    second.mount = legacy_io;
    assert(vfs_mount("/block", &node) == -1 && error_code == EIO);
    second.mount = unsupported;
    assert(vfs_mount("/block", &node) == -1 && error_code == EINVAL);
    first.mount = unsupported;
    assert(vfs_mount("/block", &node) == -1 && error_code == EOPNOTSUPP);
    first.mount = legacy; second.mount = legacy;
    assert(vfs_mount("/block", &node) == -1 && error_code == EINVAL);
    second.mount = success;
    assert(vfs_mount("/block", &node) == 0 && node.fsid == 2 && node.root == &node && node.is_mount);
    node = {}; entered = 0; access = false;
    assert(vfs_mount("/block", &node) == -1 && error_code == EACCES && !entered);
    node = {}; node.fsid = 9; access = true; fs_reject_overmount[9] = true;
    assert(vfs_mount("/block", &node) == -1 && error_code == EBUSY && !entered);
    assert(node.fsid == 9 && !node.is_mount && !node.root);
    assert(!lock_depth);
}
