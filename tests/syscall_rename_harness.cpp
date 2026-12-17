// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

constexpr int VFS_STATUS_SUCCESS = 0;
constexpr int IME_FILE_REMOVE = 1, IME_FILE_WRITE = 2, file_dir = 2, file_none = 1;
constexpr size_t USER_PATH_MAX = 4096;
constexpr int AT_FDCWD = -100;
struct vfs_node
{
    bool native;
    bool deleted;
    int references;
    int type;
    vfs_node *root;
};
using vfs_node_t = vfs_node *;
static vfs_node native_root, other_root, legacy_root, source_node, target_node;
static std::map<std::string, vfs_node_t> paths;
static unsigned deletes, renames, copies;
static int last_error, rename_error, copy_error_at, resolve_error_at;
static bool deny_move, saw_existing_target;
static vfs_node_t denied_node;
static vfs_node_t denied_lookup;
static std::string denied_path;
static std::string last_destination;
static int path_allocations;

static char *path_copy(const std::string &value)
{
    char *result = static_cast<char *>(std::malloc(value.size() + 1));
    if (result) { ++path_allocations; std::memcpy(result, value.c_str(), value.size() + 1); }
    return result;
}
static void path_free(void *pointer)
{
    if (pointer) --path_allocations;
    std::free(pointer);
}

static void permissions_set_file_error(int value) { last_error = value; }
static int permissions_file_error() { return last_error; }
static int vfs_last_error() { return last_error ? last_error : EIO; }
static bool ext4fs_owns_node(vfs_node_t node) { return node && node->native; }
static vfs_node_t lookup(const char *path)
{
    last_error = 0;
    auto found = paths.find(path);
    if (found == paths.end()) return nullptr;
    if (found->second == denied_lookup) { last_error = EACCES; return nullptr; }
    assert(!found->second->deleted);
    ++found->second->references;
    return found->second;
}
static vfs_node_t vfs_open_no_follow(const char *path) { return lookup(path); }
static vfs_node_t vfs_open(const char *path) { return lookup(path); }
static int vfs_close(vfs_node_t node)
{
    assert(node && node->references > 1);
    --node->references;
    return 0;
}
static bool vfs_check_access(vfs_node_t node, const char *path, int)
{
    last_error = 0;
    if ((node && node == denied_node) || (path && path == denied_path))
    {
        last_error = EACCES;
        return false;
    }
    return true;
}
static bool vfs_check_child_creation(vfs_node_t parent, const char *)
{
    // denied_node in this fixture forbids creation inside that directory.
    // Actual canonical child/IME policy is covered by the joint policy test.
    return vfs_check_access(parent, nullptr, IME_FILE_WRITE);
}
static bool permissions_file_move(vfs_node_t, const char *)
{
    if (deny_move) { last_error = EACCES; return false; }
    return true;
}
static int vfs_delete(vfs_node_t node)
{
    ++deletes;
    assert(node->references == 2);
    for (auto found = paths.begin(); found != paths.end();)
    {
        if (found->second == node) found = paths.erase(found);
        else ++found;
    }
    node->references = 0;
    node->deleted = true;
    return 0;
}
static int vfs_rename(vfs_node_t node, const char *destination)
{
    ++renames;
    last_destination = destination;
    auto found = paths.find(destination);
    saw_existing_target = found != paths.end();
    if (node->native && found != paths.end()) assert(found->second->references == 1);
    if (rename_error) { last_error = rename_error; return -1; }
    if (found != paths.end())
    {
        assert(found->second != node);
        found->second->references = 0;
        found->second->deleted = true;
    }
    for (auto old = paths.begin(); old != paths.end();)
    {
        if (old->second == node) old = paths.erase(old);
        else ++old;
    }
    paths[destination] = node;
    return 0;
}
static int copy_string_from_user(char **output, const char *input, size_t)
{
    if (int(copies++) == copy_error_at) return -EFAULT;
    *output = path_copy(input);
    return *output ? 0 : -ENOMEM;
}
static char *vfs_cwd_path_build(const char *input)
{
    return path_copy(input[0] == '/' ? input : std::string("/native/") + input);
}
static int resolve_user_path_at(int directory, const char *input, char **output)
{
    if (directory == resolve_error_at) return -EBADF;
    const char *base = directory == 10 ? "/native/" : directory == 11 ? "/other/" : "/legacy/";
    *output = path_copy(input[0] == '/' ? input : std::string(base) + input);
    return *output ? 0 : -ENOMEM;
}
static char *get_parent_path(const char *path)
{
    const char *slash = strrchr(path, '/');
    return path_copy(slash == path ? "/" : std::string(path, size_t(slash - path)));
}
#define SYSCALL_FAULT_(error) (uint64_t(-int64_t(error)))
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#define free path_free
#include "syscall_rename_production.inc"
#undef free

static void fixture(vfs_node_t source_root = &native_root, vfs_node_t destination_root = &native_root,
                    bool destination_exists = true)
{
    native_root = {true, false, 1, file_dir, &native_root};
    other_root = {true, false, 1, file_dir, &other_root};
    legacy_root = {false, false, 1, file_dir, &legacy_root};
    source_node = {source_root->native, false, 1, file_none, source_root};
    target_node = {destination_root->native, false, 1, file_none, destination_root};
    paths.clear();
    paths["/native"] = &native_root;
    paths["/other"] = &other_root;
    paths["/legacy"] = &legacy_root;
    paths["/source"] = &source_node;
    if (destination_exists) paths["/destination"] = &target_node;
    deletes = renames = copies = 0;
    last_error = rename_error = 0;
    copy_error_at = resolve_error_at = -1000;
    deny_move = saw_existing_target = false;
    denied_node = nullptr;
    denied_lookup = nullptr;
    denied_path.clear();
    last_destination.clear();
}

static void move_paths(const char *destination_parent, bool target = true)
{
    paths.erase("/destination");
    if (target) paths[std::string(destination_parent) + "/target"] = &target_node;
}

static int64_t invoke(bool at, const char *destination)
{
    char old_path[] = "/source";
    return int64_t(at ? sys_renameat(AT_FDCWD, old_path, AT_FDCWD, const_cast<char *>(destination)) :
                       sys_rename(old_path, const_cast<char *>(destination)));
}

static void balanced()
{
    assert(path_allocations == 0);
    assert(source_node.references == 1);
    assert(target_node.references == (target_node.deleted ? 0 : 1));
    assert(native_root.references == 1 && other_root.references == 1 && legacy_root.references == 1);
}

int main()
{
    for (bool at : {false, true})
    {
        for (bool exists : {false, true})
        {
            fixture(&native_root, &native_root, exists);
            move_paths("/native", exists);
            assert(invoke(at, "/native/target") == 0);
            assert(renames == 1 && !deletes && saw_existing_target == exists);
            assert(paths["/native/target"] == &source_node && !paths.count("/source"));
            balanced();
        }
        fixture();
        move_paths("/native");
        rename_error = EIO;
        assert(invoke(at, "/native/target") == -EIO);
        assert(renames == 1 && !deletes && !target_node.deleted && paths["/source"] == &source_node);
        balanced();
        for (unsigned crossing = 0; crossing < 4; ++crossing)
        {
            fixture(crossing == 1 || crossing == 3 ? &legacy_root : &native_root,
                    crossing == 0 ? &legacy_root : crossing == 2 ? &other_root : &native_root,
                    crossing != 3);
            const char *parent = crossing == 0 ? "/legacy" : crossing == 2 ? "/other" : "/native";
            move_paths(parent, crossing != 3);
            std::string destination = std::string(parent) + "/target";
            assert(invoke(at, destination.c_str()) == -EXDEV);
            assert(!deletes && !renames && !target_node.deleted && paths["/source"] == &source_node);
            balanced();
        }
        for (unsigned denial = 0; denial < 4; ++denial)
        {
            fixture();
            move_paths("/native");
            if (denial == 0) deny_move = true;
            if (denial == 1) denied_node = &source_node;
            if (denial == 2) denied_node = &target_node;
            if (denial == 3) denied_node = &native_root;
            assert(invoke(at, "/native/target") == -EACCES);
            assert(!deletes && !renames && !target_node.deleted);
            balanced();
        }
        fixture();
        assert(invoke(at, "/missing/target") == -ENOENT && !deletes && !renames);
        balanced();
        fixture(&legacy_root, &native_root, false);
        move_paths("/native", false);
        denied_lookup = &native_root;
        assert(invoke(at, "/native/target") == -EACCES && !deletes && !renames);
        balanced();
        fixture();
        move_paths("/native");
        native_root.type = file_none;
        assert(invoke(at, "/native/target") == -ENOTDIR && !deletes && !renames);
        balanced();

        fixture(&legacy_root, &legacy_root);
        move_paths("/legacy");
        assert(invoke(at, "/legacy/target") == 0 && deletes == 1 && renames == 1 && !saw_existing_target);
        balanced();
        fixture();
        paths["/native/same"] = &source_node;
        assert(invoke(at, "/native/same") == 0 && !deletes && !renames);
        balanced();
    }
    for (int fault : {0, 1})
    {
        fixture();
        copy_error_at = fault;
        assert(invoke(false, "/native/target") == -EFAULT && !deletes && !renames);
        balanced();
    }
    fixture();
    char old_path[] = "source", new_path[] = "target";
    resolve_error_at = 10;
    assert(int64_t(sys_renameat(10, old_path, 10, new_path)) == -EBADF && !deletes && !renames);
    balanced();
    fixture();
    resolve_error_at = 11;
    assert(int64_t(sys_renameat(10, old_path, 11, new_path)) == -EBADF);
    assert(!deletes && !renames);
    balanced();
    puts("native syscall rename replacement is atomic; cross-device and failed operations preserve targets");
}
