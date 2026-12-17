#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <xmount.h>

#define MIN(a, b) ((a) < (b) ? (a) : (b))

struct page_directory_t {};
struct vfs_node { bool is_mount; unsigned type; const char *name; };
struct vfs_filesystem { const char *name; };
using vfs_node_t = vfs_node *;
using vfs_filesystem_t = vfs_filesystem *;
struct statfs
{
    uint64_t f_bsize, f_frsize, f_blocks, f_bfree, f_bavail, f_flags;
};
constexpr unsigned file_dir = 2, IME_FILE_STAT = 8;
constexpr size_t XAPI_USER_PATH_MAX = 4096;
static page_directory_t pagedir;
static vfs_node node;
static vfs_filesystem filesystem;
static statfs usage;
static int pins, closes, backend_queries, copy_error, open_error, backend_error;
static bool no_pagedir, denied, native, no_filesystem;

static page_directory_t *xapi_current_pagedir() { return no_pagedir ? nullptr : &pagedir; }
static int xapi_copy_string_from_user(char **out, const char *path, size_t capacity)
{
    if (copy_error) return copy_error;
    if (!path || uintptr_t(path) < 4096) return -EFAULT;
    if (strlen(path) >= capacity) return -ENAMETOOLONG;
    *out = strdup(path);
    return *out ? 0 : -ENOMEM;
}
static vfs_node_t vfs_open(const char *path)
{
    assert(!pins && path);
    if (open_error) return nullptr;
    ++pins;
    return &node;
}
static int vfs_last_error() { return denied ? EACCES : open_error; }
static bool vfs_check_access(vfs_node_t value, const char *, unsigned access)
{
    assert(value == &node && pins == 1 && access == IME_FILE_STAT);
    return !denied;
}
static void vfs_close(vfs_node_t value) { assert(value == &node && pins-- == 1); ++closes; }
static vfs_filesystem_t get_filesystem_node(vfs_node_t value)
{
    assert(value == &node && pins == 1 && !denied);
    return no_filesystem ? nullptr : &filesystem;
}
static bool ext4fs_owns_node(vfs_node_t value) { assert(value == &node && pins == 1); return native; }
static int ext4fs_statfs(vfs_node_t value, statfs *out)
{
    assert(value == &node && pins == 1 && !denied && node.is_mount);
    ++backend_queries;
    *out = usage;
    return backend_error;
}
static int fatfs_statfs(vfs_node_t value, statfs *out) { return ext4fs_statfs(value, out); }
static bool iso9660fs_owns_node(vfs_node_t value)
{
    assert(value == &node && pins == 1);
    return !no_filesystem && !strcmp(filesystem.name, "iso9660");
}
static int iso9660fs_statfs(vfs_node_t value, statfs *out) { return ext4fs_statfs(value, out); }
static bool copy_to_user_pagedir(page_directory_t *directory, void *out, const void *in, size_t size)
{
    assert(directory == &pagedir && !pins && size == sizeof(XMountInfo));
    if (uintptr_t(out) < 4096) return false;
    memcpy(out, in, size);
    return true;
}

#include <mount_info.inc>

static void reset()
{
    assert(!pins);
    node = {true, file_dir, "data"};
    filesystem = {"ext4"};
    usage = {4096, 4096, 1000, 250, 200, 0};
    closes = backend_queries = copy_error = open_error = backend_error = 0;
    no_pagedir = denied = no_filesystem = false;
    native = true;
}

static int query(XMountInfo *out)
{
    return (int64_t)do_xapi_QueryMountInfo((uint64_t)"/mnt/data", (uint64_t)out);
}

int main()
{
    XMountInfo result{};
    reset();
    assert(query(&result) == 0 && !pins && closes == 1 && backend_queries == 1);
    assert(!strcmp(result.name, "data") && !strcmp(result.filesystem, "ext4"));
    assert(result.total_bytes == 4096000 && result.free_bytes == 1024000 && result.available_bytes == 819200);
    assert(result.flags == XMOUNT_CAPACITY_VALID && !result.reserved);

    reset(); native = false; filesystem.name = "fatfs"; usage.f_frsize = 0;
    assert(query(&result) == 0 && backend_queries == 1 && result.total_bytes == 4096000);
    assert(!strcmp(result.filesystem, "fatfs"));
    reset(); native = false; filesystem.name = "iso9660"; usage = {2048, 2048, 64, 0, 0, 1};
    assert(query(&result) == 0 && backend_queries == 1 && result.total_bytes == 64 * 2048);
    assert(!strcmp(result.filesystem, "iso9660") && !result.free_bytes && !result.available_bytes);
    assert(result.flags == (XMOUNT_CAPACITY_VALID | XMOUNT_READ_ONLY));
    reset(); usage.f_flags = 1; usage.f_bavail = 0;
    assert(query(&result) == 0 && result.flags == (XMOUNT_CAPACITY_VALID | XMOUNT_READ_ONLY));
    assert(result.free_bytes == 1024000 && result.available_bytes == 0);
    reset(); usage.f_bfree = 2000; usage.f_bavail = UINT64_MAX;
    assert(query(&result) == 0 && result.free_bytes == result.total_bytes && result.available_bytes == result.total_bytes);
    reset(); usage.f_blocks = 0;
    assert(query(&result) == 0 && (result.flags & XMOUNT_CAPACITY_VALID) && !result.total_bytes && !result.free_bytes);
    reset(); usage.f_bsize = usage.f_frsize = 0;
    assert(query(&result) == 0 && !(result.flags & XMOUNT_CAPACITY_VALID));
    reset(); usage.f_blocks = UINT64_MAX;
    assert(query(&result) == 0 && !result.total_bytes && !(result.flags & XMOUNT_CAPACITY_VALID));
    reset(); backend_error = -EIO;
    assert(query(&result) == 0 && !result.flags && !result.total_bytes && closes == 1);
    reset(); native = false; filesystem.name = "tmpfs";
    assert(query(&result) == 0 && !backend_queries && !result.flags && !strcmp(result.filesystem, "tmpfs"));
    reset(); native = false; no_filesystem = true; node.name = "";
    assert(query(&result) == 0 && !backend_queries && !result.filesystem[0] && !strcmp(result.name, "/"));
    reset(); std::string long_name(1024, 'a'); node.name = long_name.c_str(); filesystem.name = long_name.c_str();
    assert(query(&result) == 0 && strlen(result.name) == 255 && strlen(result.filesystem) == 31);

    reset(); node.is_mount = false;
    assert(query(&result) == -ENODEV && closes == 1 && !backend_queries);
    reset(); node.type = 1;
    assert(query(&result) == -ENODEV && closes == 1 && !backend_queries);
    reset(); denied = true;
    assert(query(&result) == -EACCES && closes == 1 && !backend_queries);
    reset(); open_error = ENOENT;
    assert(query(&result) == -ENOENT && !closes && !backend_queries);
    reset(); copy_error = -ENAMETOOLONG;
    assert(query(&result) == -ENAMETOOLONG && !closes);
    reset(); no_pagedir = true;
    assert(query(&result) == -EFAULT && !closes);
    reset();
    assert(query(nullptr) == -EFAULT && !closes);
    assert(query((XMountInfo *)1) == -EFAULT && closes == 1 && !pins);
    assert((int64_t)do_xapi_QueryMountInfo(1, (uint64_t)&result) == -EFAULT && !pins);
    puts("mount_info: FAT/ext4 usage, mount identity, unknown capacity, overflow, permissions and user copies PASS");
}
