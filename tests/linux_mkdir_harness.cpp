#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <cstdio>

struct Process { bool linux_abi = true; uint16_t umask = 0022; };
struct Task { Process *parent_group; };
static Process process;
static Task task{&process};
using pcb_t = Process *;
using tcb_t = Task *;
struct Node { uint16_t mode = 0; };
using vfs_node_t = Node *;
using errno_t = int;
constexpr int VFS_STATUS_SUCCESS = 0, USER_PATH_MAX = 4096;
static Node existing;
static unsigned creates, lookups, closes;
static int create_error;
static uint16_t observed_mode;
static tcb_t get_current_task() { return &task; }
static uint32_t current_uid() { return 1000; }
static uint32_t current_gid() { return 1000; }
static int copy_string_from_user(char **target, const char *source, size_t)
{ *target = strdup(source); return 0; }
static char *vfs_cwd_path_build(const char *path) { return strdup(path); }
static int resolve_user_path_at(int, const char *path, char **target)
{ *target = strdup(path); return 0; }
static vfs_node_t vfs_open_no_follow(const char *path)
{
    ++lookups;
    // Includes a pre-existing ordinary file or dangling symlink: both are EEXIST.
    return strcmp(path, "/new") ? &existing : nullptr;
}
static void vfs_close(vfs_node_t) { ++closes; }
static vfs_node_t vfs_open(const char *) { return nullptr; }
static bool ext4fs_owns_node(vfs_node_t) { return true; }
static void stamp_node_owner(vfs_node_t) {}
static int vfs_last_error() { return create_error; }
static int vfs_mkdir_mode(const char *, uint16_t mode, uint32_t uid, uint32_t gid)
{
    ++creates;
    observed_mode = mode;
    assert(uid == 1000 && gid == 1000);
    return create_error ? -1 : 0;
}
static int vfs_mkdir(const char *path) { return vfs_mkdir_mode(path, 0755, 1000, 1000); }
static int vfs_mkdir_leaf_mode(const char *path, uint16_t mode, uint32_t uid, uint32_t gid)
{ return vfs_mkdir_mode(path, mode, uid, gid); }
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#include "mkdir.inc"

int main()
{
    create_error = EACCES;
    const char *paths[] = {"/", "/users", "/existing-file", "/dangling-link"};
    for (const char *path : paths)
    {
        assert(int64_t(sys_mkdir(const_cast<char *>(path), 0777)) == -EEXIST);
        assert(int64_t(sys_mkdirat(-100, const_cast<char *>(path), 0777)) == -EEXIST);
    }
    assert(creates == 0 && closes == 8 && lookups == 8);
    char fresh[] = "/new";
    assert(int64_t(sys_mkdir(fresh, 0777)) == -EACCES && creates == 1);
    assert(int64_t(sys_mkdirat(-100, fresh, 0777)) == -EACCES && creates == 2);
    create_error = 0;
    assert(sys_mkdir(fresh, 0777) == 0 && observed_mode == 0755);
    assert(sys_mkdirat(-100, fresh, 0777) == 0);
    unsigned old_lookups = lookups;
    process.linux_abi = false;
    char root[] = "/";
    assert(sys_mkdir(root, 0777) == 0 && lookups == old_lookups);
    assert(int64_t(sys_mkdir(nullptr, 0777)) == -EINVAL);
    assert(int64_t(sys_mkdirat(-100, nullptr, 0777)) == -EINVAL);
    puts("PASS: Linux mkdir existing-path errno, creation denial, umask, and native behavior");
}
