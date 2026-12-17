#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using errno_t = int;
constexpr int EOK = 0, VFS_STATUS_FAILED = -1, VFS_STATUS_SUCCESS = 0, USER_PATH_MAX = 4096;
constexpr uint16_t file_dir = 2;
struct Node
{
    std::string path;
    uint16_t type = file_dir, mode = 0755;
    uint32_t uid = 0, gid = 0, references = 0;
};
using vfs_node_t = Node *;
static std::map<std::string, Node> nodes;
static std::mutex backend;
static std::atomic<unsigned> creates{0}, legacy_calls{0}, live_paths{0};
static std::atomic<int> fail_allocation{-1};
static thread_local int error;
static thread_local bool allowed = true, traversal_ready = true;
static void permissions_clear_file_error() { error = 0; }
static int permissions_file_error() { return error; }
static void permissions_set_file_error(int value) { error = value; }
static int vfs_last_error() { return error ? error : EIO; }
struct ReadonlyTraversalGuard { bool ready() const { return traversal_ready; } };
static char *checked_strdup(const char *value)
{
    if (fail_allocation >= 0 && fail_allocation.fetch_sub(1) == 0) return nullptr;
    char *copy = ::strdup(value);
    if (copy) ++live_paths;
    return copy;
}
static void checked_free(void *value)
{
    if (value) --live_paths;
    ::free(value);
}
static vfs_node_t lookup(const char *path)
{
    permissions_clear_file_error();
    if (strcmp(path, "/denied/child") == 0) { error = EACCES; return nullptr; }
    std::lock_guard<std::mutex> guard(backend);
    auto found = nodes.find(path);
    if (found == nodes.end()) return nullptr; // Legacy VFS lookup leaves errno clear.
    ++found->second.references;
    return &found->second;
}
static vfs_node_t vfs_open(const char *path) { return lookup(path); }
static vfs_node_t vfs_open_no_follow(const char *path) { return lookup(path); }
static void vfs_close(vfs_node_t node)
{
    std::lock_guard<std::mutex> guard(backend);
    assert(node->references);
    --node->references;
}
static bool check_child_creation(vfs_node_t, const char *)
{
    if (!allowed) error = EACCES;
    return allowed;
}
static int create_child(vfs_node_t parent, const char *leaf, uint16_t type, int, bool explicit_mode,
                        uint16_t mode, uint32_t uid, uint32_t gid, vfs_node_t *)
{
    assert(parent && parent->references && parent->type == file_dir && explicit_mode);
    assert(*leaf && !strchr(leaf, '/'));
    std::lock_guard<std::mutex> guard(backend);
    std::string path = parent->path + (parent->path == "/" ? "" : "/") + leaf;
    if (nodes.count(path)) return -EEXIST;
    nodes.emplace(path, Node{path, type, mode, uid, gid, 0});
    ++creates;
    return 0;
}
#define callbackof(node, operation) 0
#define streq(first, second) (strcmp(first, second) == 0)
#define strdup checked_strdup
#define free checked_free
#include "vfs_mkdir.inc"
#undef free
#undef strdup

struct Process { bool linux_abi = true; uint16_t umask = 0022; };
struct Task { Process *parent_group; };
using pcb_t = Process *;
using tcb_t = Task *;
static Process process;
static Task task{&process};
static Task *get_current_task() { return &task; }
static uint32_t current_uid() { return 1234; }
static uint32_t current_gid() { return 5678; }
static bool ext4fs_owns_node(vfs_node_t) { return true; }
static void stamp_node_owner(vfs_node_t) { assert(false); }
static int copy_string_from_user(char **copy, const char *source, size_t)
{
    if (uintptr_t(source) < 4096) return -EFAULT;
    *copy = checked_strdup(source);
    return *copy ? 0 : -ENOMEM;
}
static char *vfs_cwd_path_build(const char *path) { return checked_strdup(path); }
static int resolve_user_path_at(int, const char *path, char **copy) { return copy_string_from_user(copy, path, 4096); }
static int vfs_mkdir_mode(const char *, uint16_t, uint32_t, uint32_t) { ++legacy_calls; return 0; }
static int vfs_mkdir(const char *) { ++legacy_calls; return 0; }
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#define SYSCALL_FAULT_(value) uint64_t(-int64_t(value))
#define free checked_free
#include "mkdir_syscalls.inc"
#undef free

int main()
{
    nodes.emplace("/", Node{"/"});
    nodes.emplace("/project", Node{"/project"});
    nodes.emplace("/project/file", Node{"/project/file", 1});
    nodes.emplace("/project/link", Node{"/project/link", 4});
    assert(vfs_mkdir_leaf_mode("/missing/child", 0755, 1, 2) == -1 && error == ENOENT && creates == 0);
    assert(vfs_mkdir_leaf_mode("/project/file/child", 0755, 1, 2) == -1 && error == ENOTDIR);
    for (const char *name : {"/", "/project", "/project/file", "/project/link", "/project/.", "/project/.."})
        assert(vfs_mkdir_leaf_mode(name, 0755, 1, 2) == -1 && error == EEXIST);
    assert(vfs_mkdir_leaf_mode("/denied/child/leaf", 0755, 1, 2) == -1 && error == EACCES);
    allowed = false;
    assert(vfs_mkdir_leaf_mode("/project/new", 0755, 1, 2) == -1 && error == EACCES);
    allowed = true;
    for (int failure = 0; failure < 2; ++failure)
    {
        fail_allocation = failure;
        assert(vfs_mkdir_leaf_mode("/project/new", 0755, 1, 2) == -1 && error == ENOMEM);
        fail_allocation = -1;
        assert(live_paths == 0);
    }
    traversal_ready = false;
    assert(vfs_mkdir_leaf_mode("/project/new", 0755, 1, 2) == -1 && error == EBUSY);
    traversal_ready = true;
    char leaf[] = "/project/node_modules/";
    assert(sys_mkdir(leaf, 0777) == 0);
    assert(nodes.at("/project/node_modules").mode == 0755 && nodes.at("/project/node_modules").uid == 1234);
    char second[] = "/project/second";
    assert(sys_mkdirat(-100, second, 0700) == 0 && nodes.at(second).mode == 0700 && nodes.at(second).gid == 5678);
    assert(int64_t(sys_mkdir(nullptr, 0777)) == -EINVAL);
    assert(int64_t(sys_mkdir((char *)1, 0777)) == -EFAULT);
    assert(int64_t(sys_mkdirat(-100, (char *)1, 0777)) == -EFAULT);
    std::vector<std::thread> workers;
    for (unsigned i = 0; i < 32; ++i)
        workers.emplace_back([i] {
            std::string path = "/project/node_modules/package-" + std::to_string(i);
            assert(sys_mkdir(path.data(), 0750) == 0);
            assert(int64_t(sys_mkdir(path.data(), 0750)) == -EEXIST);
        });
    for (auto &worker : workers) worker.join();
    assert(creates == 34 && !legacy_calls);
    process.linux_abi = false;
    char native[] = "/recursive/native/path";
    assert(sys_mkdir(native, 0777) == 0 && sys_mkdirat(-100, native, 0777) == 0 && legacy_calls == 2);
    assert(live_paths == 0);
    for (auto &entry : nodes) assert(entry.second.references == 0);
    std::puts("PASS: actual POSIX mkdir leaf semantics, missing parents, errno, permissions, mode/umask, OOM and parallel siblings");
}
