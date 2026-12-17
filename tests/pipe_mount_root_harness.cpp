#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>

using errno_t = int;
struct vfs_node { unsigned type; uint64_t size; int fsid; void *handle; };
using vfs_node_t = vfs_node *;
struct pipe_info_t { unsigned ptr; };
struct pipe_specific_t { pipe_info_t *info; };
constexpr int PIEFS_REGISTER_ID = 3, VFS_STATUS_FAILED = -1, VFS_STATUS_SUCCESS = 0, EOK = 0;
constexpr unsigned file_dir = 2, file_pipe = 0x100;
static int pipefs_id = 6, close_error, closed;
static vfs_node_t pipefs_root;
static int vfs_close_cached_backend(vfs_node_t node)
{
    assert(node->fsid == 2 && node->handle == (void *)1);
    ++closed;
    if (close_error) return close_error;
    node->handle = nullptr;
    return 0;
}

#include <pipe_mount.inc>

int main()
{
    vfs_node root{file_dir, 500, 2, (void *)1};
    assert(pipefs_mount("/disk", &root) == VFS_STATUS_FAILED && !closed);
    close_error = -EIO;
    assert(pipefs_mount((const char *)PIEFS_REGISTER_ID, &root) == -EIO);
    assert(!pipefs_root && root.fsid == 2 && root.handle == (void *)1);
    close_error = 0;
    assert(pipefs_mount((const char *)PIEFS_REGISTER_ID, &root) == 0 && closed == 2);
    assert(pipefs_root == &root && root.fsid == pipefs_id && !root.handle && root.type == file_dir && !root.size);
    pipefs_open((void *)1, "pipe", &root);
    assert(root.type == file_dir && !root.handle);
    // Root metadata must never interpret an inherited/endpoint handle.
    assert(pipefs_stat((void *)1, &root) == EOK && root.type == file_dir && !root.size);
    pipe_info_t info{37};
    pipe_specific_t spec{&info};
    vfs_node endpoint{};
    pipefs_open(nullptr, "endpoint", &endpoint);
    assert(endpoint.type == file_pipe);
    assert(pipefs_stat(&spec, &endpoint) == EOK && endpoint.size == 37);
    spec.info = nullptr;
    assert(pipefs_stat(&spec, &endpoint) == EOK);
    assert(pipefs_stat(nullptr, &endpoint) == EOK);
    assert(pipefs_stat(nullptr, nullptr) == -EINVAL);
    puts("pipe mount root: covered ext4/FAT handle retirement, directory browsing and endpoint stat PASS");
}
