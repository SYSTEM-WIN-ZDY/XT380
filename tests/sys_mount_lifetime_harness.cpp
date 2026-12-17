// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>

struct vfs_node
{
    vfs_node *parent     = nullptr;
    void     *child      = nullptr;
    char     *name       = nullptr;
    bool      is_mount   = false;
    int       references = 0;
};
using vfs_node_t = vfs_node *;
struct vfs_filesystem
{
    uintptr_t id;
};
using vfs_filesystem_t = vfs_filesystem *;
static vfs_node       root, target, source;
static vfs_filesystem filesystem;
static int            mount_error, file_error, mounts;
static int            allocations;
constexpr unsigned    USER_PATH_MAX = 4096, MS_RDONLY = 1, MS_MOVE = 8192, MS_BIND = 4096, MS_REMOUNT = 32;
constexpr int         VFS_STATUS_FAILED = -1;
#define SYSCALL_FAULT_(error) (-int64_t(error))
#define sys_(name, ...)       static int64_t sys_##name(__VA_ARGS__)

static char *duplicate(const char *text)
{
    ++allocations;
    return strdup(text);
}
static void *allocate(size_t bytes)
{
    ++allocations;
    return std::malloc(bytes);
}
static void release(void *memory)
{
    if (memory)
    {
        assert(allocations-- > 0);
        std::free(memory);
    }
}

static int copy_string_from_user(char **out, const char *in, unsigned)
{
    if (uintptr_t(in) < 4096) return -EFAULT;
    *out = duplicate(in);
    return *out ? 0 : -ENOMEM;
}
static char *vfs_cwd_path_build(const char *path)
{
    return !strcmp(path, "oom") ? nullptr : duplicate(path);
}
static vfs_node_t vfs_open(const char *path)
{
    vfs_node_t node = !strcmp(path, "/target") ? &target : !strcmp(path, "/source") ? &source : nullptr;
    if (node) ++node->references;
    return node;
}
static void vfs_close(vfs_node_t node)
{
    assert(node && node->references-- == 1);
    file_error = 0;
}
static vfs_filesystem_t get_filesystem(const char *type)
{
    if (!strcmp(type, "iso9660"))
    {
        filesystem.id = 0;
        return &filesystem;
    }
    if (!strcmp(type, "pseudo"))
    {
        filesystem.id = 7;
        return &filesystem;
    }
    return nullptr;
}
static int vfs_mount(const char *path, vfs_node_t node)
{
    assert(node == &target && node->references == 1 && path);
    if (!filesystem.id) assert(!strcmp(path, "iso9660:/source"));
    ++mounts;
    file_error = mount_error;
    return mount_error ? -1 : 0;
}
static int vfs_last_error()
{
    return file_error;
}
#define free   release
#define malloc allocate
#include "sys_mount.inc"
#undef malloc
#undef free

static int64_t attempt(const char *src, const char *point, const char *type, unsigned flags = 0)
{
    int64_t result =
        sys_mount(const_cast<char *>(src), const_cast<char *>(point), const_cast<char *>(type), flags, nullptr);
    assert(!source.references && !target.references && !allocations);
    return result;
}

int main()
{
    target.parent = source.parent = &root;
    char source_name[] = "source", target_name[] = "target";
    source.name = source_name;
    target.name = target_name;
    assert(attempt("/source", "/target", "iso9660") == 0 && mounts == 1);
    mount_error = EBUSY;
    assert(attempt("/source", "/target", "iso9660") == -EBUSY);
    mount_error = EIO;
    assert(attempt(nullptr, "/target", "pseudo") == -EIO);
    mount_error = 0;
    assert(attempt(nullptr, "/target", "pseudo") == 0);
    assert(attempt("/source", "/target", nullptr) == -EINVAL);
    assert(attempt("/source", "/target", "absent") == -EINVAL);
    assert(attempt(nullptr, "/target", "iso9660") == -EINVAL);
    assert(attempt("/source", "/missing", "iso9660") == -ENOENT);
    assert(attempt("oom", "/target", "iso9660") == -ENOMEM);
    assert(attempt("/source", "oom", "iso9660") == -ENOMEM);
    assert(attempt("/source", "/target", reinterpret_cast<char *>(1)) == -EFAULT);
    assert(attempt(reinterpret_cast<char *>(1), "/target", "iso9660") == -EFAULT);
    assert(attempt(nullptr, "/target", nullptr, MS_MOVE) == -EOPNOTSUPP);
    assert(attempt("/source", "/target", nullptr, MS_MOVE | MS_BIND) == -EOPNOTSUPP);
    assert(attempt("/missing", "/target", nullptr, MS_MOVE) == -EOPNOTSUPP);
    assert(attempt("/source", "/target", nullptr, MS_REMOUNT) == -EOPNOTSUPP);
    source.is_mount = true;
    assert(attempt("/source", "/target", nullptr, MS_MOVE) == -EOPNOTSUPP);
}
