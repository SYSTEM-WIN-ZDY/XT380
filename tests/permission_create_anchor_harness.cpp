// SPDX-License-Identifier: Apache-2.0
#include "permission_anchor_base.inc"
#include "permission_anchor_ime.inc"
static bool vfs_is_readonly(vfs_node_t node) { return node && node->readonly; }
#include "permission_anchor_vfs.inc"
static int native_allocation_fail = -1, native_strings;
static char *native_strdup(const char *text)
{
    assert(!locked);
    if (native_allocation_fail >= 0 && native_allocation_fail-- == 0) return nullptr;
    char *copy = strdup(text);
    if (copy) ++native_strings;
    return copy;
}
static void native_free(void *pointer)
{
    assert(!locked);
    if (pointer) --native_strings;
    free(pointer);
}
#define strdup native_strdup
#define free native_free
#include "permission_anchor_native.inc"
#undef strdup
#undef free

using errno_t = int;
static constexpr int VFS_STATUS_SUCCESS = 0, VFS_STATUS_FAILED = -1;
static constexpr int AT_FDCWD = -100;
static constexpr size_t USER_PATH_MAX = 4096;
static unsigned native_dispatches;
static vfs_node_t expected_replacement;
static bool ext4fs_owns_node(vfs_node_t node) { return node && node->native; }
static bool vfs_uses_managed_lifetime(vfs_node_t node) { return ext4fs_owns_node(node); }
// The namespace transaction belongs to the VFS lifetime tests; this fixture
// exercises native dispatch with traversal admission available.
struct ReadonlyTraversalGuard
{
    bool ready() const { assert(!locked); return true; }
};
static void do_update(vfs_node_t) { assert(!locked); }
static int dispatch_native_rename(void *handle, const char *destination)
{
    ++native_dispatches;
    if (expected_replacement) assert(expected_replacement->references == 1);
    return NativeAdapter::rename_node(handle, destination);
}
static struct { int (*rename)(void *, const char *); } rename_callbacks{dispatch_native_rename};
#define callbackof(node, member) (rename_callbacks.member)
#include "permission_anchor_vfs_rename.inc"
#undef callbackof

static int syscall_strings;
static char *syscall_strdup(const char *text)
{
    assert(!locked);
    char *copy = strdup(text);
    if (copy) ++syscall_strings;
    return copy;
}
static void syscall_free(void *pointer)
{
    assert(!locked);
    if (pointer) --syscall_strings;
    free(pointer);
}
static char *syscall_cwd_path_build(char *path)
{
    char *result = vfs_cwd_path_build(path);
    if (result) ++syscall_strings;
    return result;
}
static int copy_string_from_user(char **output, const char *input, size_t)
{
    *output = syscall_strdup(input);
    return *output ? 0 : -ENOMEM;
}
static int resolve_user_path_at(int directory, const char *input, char **output)
{
    if (directory != AT_FDCWD) return -EBADF;
    *output = syscall_cwd_path_build(const_cast<char *>(input));
    return *output ? 0 : -ENOMEM;
}
static int vfs_delete(vfs_node_t) { assert(false); return -1; }
#define SYSCALL_FAULT_(error) (uint64_t(-int64_t(error)))
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#define vfs_cwd_path_build syscall_cwd_path_build
#define strdup syscall_strdup
#define free syscall_free
#include "permission_anchor_sys_rename.inc"
#undef free
#undef strdup
#undef vfs_cwd_path_build
#undef sys_
#undef SYSCALL_FAULT_

int main()
{
    process_control_block app;
    thread_control_block task{&app};
    active_task = &task;
    custom(app.permission_user, XPERM_ALL);
    strcpy(app.permission_user.name, "hybrid");
    Node root{nullptr, file_dir, "/"}; root.name = "";
    Node users{&root, file_dir, "/users"}; users.name = "users";
    Node home{&users, file_dir, "/users/hybrid"}; home.name = "hybrid";
    Node private_ime{&home, file_dir, "/users/hybrid/ime"}; private_ime.name = "ime";
    Node private_settings{&root, 0, "/settings.json"}; private_settings.name = "settings.json";
    Node foreign_home{&users, file_dir, "/users/someone"}; foreign_home.name = "someone";
    rootdir = &root;
    task.cwd = &home;
    Node *nodes[] = {&root, &users, &home, &private_ime, &private_settings, &foreign_home};
    memcpy(query_nodes, nodes, sizeof(nodes));
    for (Node *node : nodes)
    {
        node->root = &root;
        ime_vfs_resolved_name(node, node->name);
    }
    assert(home.ime_protection & ANCHOR_NODE);
    assert(private_ime.ime_protection & PRIVATE_NODE);
    uint8_t required = 0;
    assert(!ime_vfs_requirements(&home, nullptr, IME_FILE_WRITE, &required));
    permissions_clear_file_error();
    required = 0;
    assert(ime_vfs_requirements(nullptr, "/users/hybrid/hybrid-note.txt", IME_FILE_WRITE, &required));
    assert(required == XPERM_NV);
    int ordinary = permissions_query_file_access("/users/hybrid/hybrid-note.txt", XFA_WRITE | XFA_CREATE);
    std::printf("ordinary home CREATE preflight returned %d (expected 0)\n", ordinary);
    std::fflush(stdout);
    assert(ordinary == 0);
    assert(permissions_query_file_access("nested/ordinary/note.txt", XFA_WRITE | XFA_CREATE) == 0);
    assert(permissions_query_file_access("ime-other/note.txt", XFA_WRITE | XFA_CREATE) == 0);
    assert(permissions_query_file_access(home.path, XFA_WRITE | XFA_CREATE) == -EACCES);
    assert(permissions_query_file_access(home.path, XFA_REMOVE) == -EACCES);
    assert(permissions_query_file_access("ime/private.txt", XFA_WRITE | XFA_CREATE) == -EACCES);
    assert(permissions_query_file_access(private_settings.path, XFA_WRITE | XFA_CREATE) == -EACCES);
    assert(permissions_query_file_access("/users/someone/settings.json", XFA_WRITE | XFA_CREATE) == -EACCES);
    // /config is an absent, fixed ancestor of the actual private pinyin path.
    // Allowing its creation would let an app replace that mandatory anchor.
    assert(permissions_query_file_access("/config/ordinary/note.txt", XFA_WRITE | XFA_CREATE) == -EACCES);
    alias_parent = &private_ime;
    char resolved[256];
    assert(permissions_query_file_access("/alias/new/note.txt", XFA_WRITE | XFA_CREATE,
                                         resolved, sizeof(resolved)) == -EACCES);
    assert(!strcmp(resolved, "/users/hybrid/ime/new/note.txt"));
    alias_parent = &home;
    assert(permissions_query_file_access("/alias/new/note.txt", XFA_WRITE | XFA_CREATE,
                                         resolved, sizeof(resolved)) == 0);
    assert(!strcmp(resolved, "/users/hybrid/new/note.txt"));
    alias_parent = nullptr;
    custom(app.permission_user, XPERM_R | XPERM_W);
    strcpy(app.permission_user.name, "hybrid");
    assert(permissions_query_file_access("hybrid-note.txt", XFA_WRITE | XFA_CREATE) == XPERM_NV);
    assert(permissions_query_file_access("settings.json", XFA_WRITE | XFA_CREATE) == (XPERM_NV | XPERM_CS));

    custom(app.permission_user, XPERM_ALL);
    strcpy(app.permission_user.name, "hybrid");
    root.root = &root;
    Node original{&home, 0, "/users/hybrid/original.txt"};
    original.name = "original.txt";
    original.root = &root;
    NativeAdapter::Node native_handle{&original};
    assert(NativeAdapter::rename_node(&native_handle, "/users/hybrid/renamed.txt") == 0);
    assert(!native_strings);
    assert(vfs_check_child_creation(&home, "renamed.txt"));
    assert(!vfs_check_access(&home, nullptr, IME_FILE_WRITE));
    assert(!vfs_check_access(&home, nullptr, IME_FILE_REMOVE));
    assert(!vfs_check_child_creation(&home, "ime"));
    assert(NativeAdapter::rename_node(&native_handle, "/users/hybrid/ime/private.txt") == -EACCES);
    assert(NativeAdapter::rename_node(&native_handle, "/settings.json") == -EACCES);
    alias_parent = &private_ime;
    assert(NativeAdapter::rename_node(&native_handle, "/alias/private.txt") == -EACCES);
    alias_parent = &home;
    assert(NativeAdapter::rename_node(&native_handle, "/alias/ordinary.txt") == 0);
    alias_parent = nullptr;
    assert(NativeAdapter::rename_node(&native_handle, "/users/hybrid/missing/note.txt") == -ENOENT);
    assert(NativeAdapter::rename_node(&native_handle, "/users/hybrid/") == -EINVAL);
    assert(NativeAdapter::rename_node(&native_handle, "relative.txt") == -EINVAL);
    for (int point = 0; point < 2; ++point)
    {
        native_allocation_fail = point;
        assert(NativeAdapter::rename_node(&native_handle, "/users/hybrid/renamed.txt") == -ENOMEM);
        assert(!native_strings);
    }
    native_allocation_fail = -1;
    Node readonly_parent{&root, file_dir, "/plain-readonly"};
    readonly_parent.name = "plain-readonly";
    readonly_parent.readonly = true;
    readonly_parent.root = &root;
    query_nodes[sizeof(nodes) / sizeof(nodes[0])] = &readonly_parent;
    assert(NativeAdapter::rename_node(&native_handle, "/plain-readonly/renamed.txt") == -EROFS);
    original.is_mount = true;
    assert(NativeAdapter::rename_node(&native_handle, "/users/hybrid/renamed.txt") == -EBUSY);
    original.is_mount = false;
    NativeAdapter::Node root_handle{&root};
    assert(NativeAdapter::rename_node(&root_handle, "/users/hybrid/renamed.txt") == -EBUSY);
    custom(app.permission_user, XPERM_R | XPERM_W);
    strcpy(app.permission_user.name, "hybrid");
    assert(NativeAdapter::rename_node(&native_handle, "/users/hybrid/renamed.txt") == -EACCES);
    assert(!native_strings && !locked);

    custom(app.permission_user, XPERM_ALL);
    strcpy(app.permission_user.name, "hybrid");
    original.handle = &native_handle;
    query_nodes[8] = &original;
    Node replacement{&home, 0, "/users/hybrid/renamed.txt"};
    replacement.name = "renamed.txt";
    replacement.root = &root;
    query_nodes[9] = &replacement;
    Node other_root{&root, file_dir, "/other-filesystem"};
    other_root.name = "other-filesystem";
    other_root.root = &other_root;
    query_nodes[10] = &other_root;
    Node other_target{&other_root, 0, "/other-filesystem/target.txt"};
    other_target.name = "target.txt";
    other_target.root = &other_root;
    query_nodes[11] = &other_target;
    auto balanced = [&]
    {
        for (Node *node : query_nodes) if (node) assert(node->references == 1);
        assert(!syscall_strings && !native_strings && !locked);
    };
    auto invoke = [&](bool at, const char *destination)
    {
        native_dispatches = 0;
        return int64_t(at ? sys_renameat(AT_FDCWD, const_cast<char *>(original.path), AT_FDCWD,
                                         const_cast<char *>(destination)) :
                            sys_rename(const_cast<char *>(original.path), const_cast<char *>(destination)));
    };
    balanced();
    for (bool at : {false, true})
    {
        expected_replacement = &replacement;
        assert(invoke(at, replacement.path) == 0 && native_dispatches == 1);
        balanced();
        expected_replacement = nullptr;
        assert(invoke(at, "/users/hybrid/fresh-destination.txt") == 0 && native_dispatches == 1);
        balanced();
        alias_parent = &home;
        assert(invoke(at, "/alias/ordinary.txt") == 0 && native_dispatches == 1);
        balanced();
        alias_parent = &private_ime;
        assert(invoke(at, "/alias/private.txt") == -EACCES && !native_dispatches);
        balanced();
        alias_parent = nullptr;
        assert(invoke(at, "/users/hybrid/ime/private.txt") == -EACCES && !native_dispatches);
        balanced();
        assert(invoke(at, "/settings.json") == -EACCES && !native_dispatches);
        balanced();
        assert(invoke(at, "/plain-readonly/renamed.txt") == -EROFS && !native_dispatches);
        balanced();
        assert(invoke(at, other_target.path) == -EXDEV && !native_dispatches);
        balanced();
        other_root.native = false;
        assert(invoke(at, other_target.path) == -EXDEV && !native_dispatches);
        balanced();
        other_root.native = true;
    }
    assert(!vfs_check_access(&home, nullptr, IME_FILE_WRITE));
    assert(!vfs_check_access(&home, nullptr, IME_FILE_REMOVE));
    puts("actual SYS rename/renameat -> VFS -> native authorization preserves policy and every lookup reference");
}
