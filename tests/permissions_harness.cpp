#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cerrno>
#include <mutex>
#include <thread>
#include <atomic>
#include <initializer_list>
#include "../include/user/permission_types.h"
#include "../include/user/file_access.h"

struct UserInfo
{
    char name[64];
    UserType user_type;
    UserPermisson user_prms;
    char **envp;
    size_t envc;
    int fgproc;
    char password[64];
};
enum { TASK_APPLICATION_LEVEL = 2, RUNNING = 1, DEATH = 3, OUT = 6, ZOMBIE = 7 };
struct process_control_block
{
    size_t pid = 42;
    uint64_t ppid = 1;
    char name[32] = "permissions-test";
    char *exe_path = (char *)"/apps/probe/probe.elf";
    UserInfo permission_user = {};
    uint64_t permission_revision = 1;
    char permission_directory[4096] = "/apps/probe";
    bool permission_file_dialog = false;
    int status = RUNNING;
};
using pcb_t = process_control_block *;
struct Node;
struct thread_control_block
{
    pcb_t parent_group;
    size_t tid = 1;
    int task_level = TASK_APPLICATION_LEVEL, status = RUNNING;
    unsigned ime_config_depth = 0;
    unsigned ime_storage_depth = 0;
    int file_access_error = 0;
    const char *permission_profile_owner = nullptr;
    Node *cwd = nullptr;
    unsigned permission_dialog_launch_depth = 0;
    Node *permission_dialog_reader = nullptr;
    bool permission_terminal_launch = false;
};
using tcb_t = thread_control_block *;
struct Node { Node *parent; int type; const char *path; Node *linkto = nullptr; };
using vfs_node_t = Node *;
enum { file_dir = 2, file_block = 4, file_symlink = 16, file_pipe = 256, file_socket = 512,
       file_stream = 8, file_ptmx = 2048, file_pts = 4096 };
enum { IME_FILE_READ, IME_FILE_WRITE, IME_FILE_REMOVE, IME_FILE_MOUNT, IME_FILE_LOOKUP,
       IME_FILE_LIST, IME_FILE_STAT, IME_FILE_READ_WRITE, IME_FILE_EXPORT };
static Node *rootdir;
static Node *alias_parent;
static Node *query_nodes[32];
static thread_local tcb_t active_task;
static thread_local int locked;
static tcb_t get_current_task() { return active_task; }
struct spin_t { std::mutex mutex; };
#define SPIN_INIT {}
spin_t create_thread_lock;
static void spin_lock(spin_t *s) { assert(!locked); s->mutex.lock(); ++locked; }
static void spin_unlock(spin_t *s) { assert(locked == 1); --locked; s->mutex.unlock(); }
static void scheduler_sleep_ns(uint64_t) { assert(!locked); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
#include "permissions_normalize.inc"
static Node *vfs_open(const char *path)
{
    assert(!locked);
    if (alias_parent && strcmp(path, "/alias") == 0) return alias_parent;
    for (Node *node : query_nodes) if (node && !strcmp(node->path, path)) return node;
    return nullptr;
}
static Node *vfs_open_no_follow(const char *path) { return vfs_open(path); }
static int closed_nodes;
static int vfs_close(Node *) { assert(!locked); ++closed_nodes; return 0; }
static char *vfs_cwd_path_build(char *path)
{
    if (path[0] == '/') return normalize_path(path);
    const char *base = active_task && active_task->cwd ? active_task->cwd->path : "/";
    size_t n = strlen(base) + strlen(path) + 2;
    char *joined = (char *)malloc(n);
    snprintf(joined, n, "%s/%s", base, path);
    char *result = normalize_path(joined);
    free(joined);
    return result;
}
static char *vfs_get_fullpath(Node *n) { assert(!locked); return strdup(n->path); }
static UserInfo root_user = {}, login_user = {};
static UserInfo *current_user = &login_user;
static pcb_t kernel_group;
static bool session_ready = true;
static bool user_session_is_ready() { return session_ready; }
struct page_directory_t {};
#include "permissions_api.inc"
#include "permissions_launch.inc"
static bool ime_vfs_requirements(Node *node, const char *path, int operation, uint8_t *required)
{
    return permissions_file_requirements(node, path, operation, required);
}
static void *checked_calloc(size_t n, size_t size) { assert(!locked); return calloc(n, size); }
static void checked_free(void *p) { assert(!locked); free(p); }
#define calloc checked_calloc
#define free checked_free
static void user_auth_process_exit(pcb_t) {}
// These tests exercise the ordinary engine; special persistence has a
// separate harness running its real implementation and filesystem adapter.
static int special_permissions_access(pcb_t, const char *, const char *, int) { return 0; }
static bool special_permissions_store_path(const char *, bool) { return false; }
static uint64_t special_permissions_path_mask(const char *, int, const char *) { return 0; }
static void special_permissions_store_exit(pcb_t) {}
static int special_permissions_get(const char *, const char *, uint64_t) { return 0; }
static int special_permissions_cached(const char *, const char *, uint64_t) { return 0; }
static int special_permissions_save(const char *, const char *, uint64_t, bool) { return 0; }
#include "permissions_production.inc"
#undef calloc
#undef free

static void custom(UserInfo &u, uint8_t bits)
{
    u = {};
    strcpy(u.name, "tester");
    u.user_type = XUT_Custom;
    u.user_prms = user_permissions_from_mask(bits);
}

static void test_launch_credentials_and_picker()
{
    process_control_block parent, child;
    thread_control_block task{&parent};
    active_task = &task;
    custom(parent.permission_user, XPERM_SR | XPERM_SW);
    strcpy(parent.permission_user.name, "old-owner");
    strcpy(parent.permission_user.password, "never-copy");
    parent.permission_file_dialog = true;
    custom(login_user, XPERM_CS);
    strcpy(login_user.name, "new-owner");
    strcpy(login_user.password, "session-secret");
    char session_name[64];
    assert(permissions_session_name(session_name, sizeof(session_name)) && !strcmp(session_name, "new-owner"));
    assert(!permissions_session_name(nullptr, sizeof(session_name)) && !permissions_session_name(session_name, 0));
    session_ready = false;
    assert(!permissions_session_name(session_name, sizeof(session_name)) && !session_name[0]);
    session_ready = true;
    permissions_process_init(&child, &parent, XPCS_SESSION);
    assert(child.permission_user.user_type == XUT_Custom && mask_of(&child.permission_user) == XPERM_CS);
    assert(!strcmp(child.permission_user.name, "new-owner") && !child.permission_user.password[0]);
    assert(!child.permission_directory[0] && !child.permission_file_dialog);
    assert(permissions_launch_matches(&child, &parent, XPCS_SESSION));

    permissions_process_init(&child, &parent, XPCS_VISITOR);
    assert(child.permission_user.user_type == XUT_Visitor && mask_of(&child.permission_user) == 96);
    assert(!strcmp(child.permission_user.name, "new-owner") && !child.permission_user.password[0]);
    assert(permissions_launch_matches(&child, &parent, XPCS_VISITOR));
    assert(!permissions_launch_matches(&child, &parent, XPCS_INHERIT));
    permissions_process_init(&child, &parent, XPCS_INHERIT);
    assert(mask_of(&child.permission_user) == (XPERM_SR | XPERM_SW));
    assert(!strcmp(child.permission_user.name, "old-owner") && !child.permission_user.password[0]);
    assert(!strcmp(child.permission_directory, parent.permission_directory) && !child.permission_file_dialog);
    assert(permissions_launch_matches(&child, &parent, XPCS_INHERIT));
    assert(!strcmp(parent.permission_user.password, "never-copy"));

    session_ready = false;
    root_user.user_type = XUT_Root;
    strcpy(root_user.name, "Root");
    permissions_process_init(&child, &parent, XPCS_SESSION);
    assert(child.permission_user.user_type == XUT_Admin && mask_of(&child.permission_user) == 124);
    assert(!strcmp(child.permission_user.name, "Root"));
    permissions_process_init(&child, nullptr, XPCS_SESSION);
    assert(child.permission_user.user_type == XUT_Admin);
    permissions_process_init(&child, &parent, XPCS_INHERIT);
    assert(mask_of(&child.permission_user) == (XPERM_SR | XPERM_SW));
    session_ready = true;
    // A logged-in Visitor or Custom is never replaced by the Admin fallback.
    login_user.user_type = XUT_Visitor;
    permissions_process_init(&child, nullptr, XPCS_SESSION);
    assert(child.permission_user.user_type == XUT_Visitor);
    custom(login_user, XPERM_R);
    permissions_process_init(&child, nullptr, XPCS_SESSION);
    assert(mask_of(&child.permission_user) == XPERM_R);

    parent.permission_user.user_type = XUT_Visitor;
    Node system_dir{nullptr, file_dir, "/system"};
    Node system_data{&system_dir, 0, "/system/kernel.krl"};
    Node foreign_settings{nullptr, 0, "/users/another/settings.json"};
    Node ordinary{nullptr, 0, "/config/README.md"};
    Node resource{nullptr, 0, "/system/resources/icon/folder.png"};
    Node image{nullptr, 0, XJ380_FILE_DIALOG_PATH};
    for (Node *node : {&system_dir, &system_data, &foreign_settings, &ordinary, &resource})
    {
        assert(permissions_file_access(node, nullptr, IME_FILE_STAT));
        assert(permissions_file_access(node, nullptr, IME_FILE_LIST));
        assert(!permissions_file_access(node, nullptr, IME_FILE_WRITE));
        assert(!permissions_file_access(node, nullptr, IME_FILE_READ_WRITE));
    }
    assert(permissions_file_access(&system_dir, nullptr, IME_FILE_READ));
    for (Node *node : {&system_data, &foreign_settings, &ordinary})
        assert(!permissions_file_access(node, nullptr, IME_FILE_READ));
    assert(permissions_file_access(&resource, nullptr, IME_FILE_READ));
    permissions_process_exec(&parent);
    assert(!parent.permission_file_dialog);
    assert(!permissions_file_access(&system_dir, nullptr, IME_FILE_LIST));
    assert(!permissions_file_access(&image, nullptr, IME_FILE_READ));
    Node terminal{nullptr, 0, XJ380_TERMINAL_PATH};
    assert(!permissions_file_access(&terminal, nullptr, IME_FILE_READ));
    {
        PermissionTerminalLaunchScope scope(true);
        assert(permissions_file_access(&terminal, nullptr, IME_FILE_READ));
        assert(!permissions_file_access(&terminal, nullptr, IME_FILE_WRITE));
        assert(!permissions_file_access(&image, nullptr, IME_FILE_READ));
        assert(!permissions_file_access(&ordinary, nullptr, IME_FILE_READ));
        scope.finish();
        assert(!task.permission_terminal_launch && !permissions_file_access(&terminal, nullptr, IME_FILE_READ));
    }
    assert(!task.permission_terminal_launch);
    {
        PermissionDialogLaunchScope scope;
        assert(task.permission_dialog_launch_depth == 1);
        assert(permissions_file_access(&image, nullptr, IME_FILE_READ));
        assert(!permissions_file_access(&image, nullptr, IME_FILE_WRITE));
        assert(!permissions_file_access(&system_data, nullptr, IME_FILE_READ));
        assert(!permissions_file_access(&ordinary, nullptr, IME_FILE_READ));
    }
    assert(task.permission_dialog_launch_depth == 0);
    assert(!permissions_file_access(&image, nullptr, IME_FILE_READ));
    int before = closed_nodes;
    { PermissionDialogReaderScope reader(&ordinary); }
    assert(closed_nodes == before + 1 && !task.permission_dialog_reader);
    {
        PermissionDialogReaderScope reader(&ordinary);
        permissions_thread_exit(&task);
    }
    assert(closed_nodes == before + 2 && !task.permission_dialog_reader);

    // Native runtime loading must work for a Custom account with no SR/NV.
    // This read-only category does not authorize writes or neighboring paths.
    custom(parent.permission_user, 0);
    Node runtime{nullptr, 0, "/system/lib/ld-xj380-x86_64.so.1"};
    Node sibling{nullptr, 0, "/system/library/private.dat"};
    for (int operation : {IME_FILE_READ, IME_FILE_STAT, IME_FILE_LIST})
        assert(permissions_file_access(&runtime, nullptr, operation));
    for (int operation : {IME_FILE_WRITE, IME_FILE_READ_WRITE, IME_FILE_REMOVE})
        assert(!permissions_file_access(&runtime, nullptr, operation));
    assert(!permissions_file_access(&sibling, nullptr, IME_FILE_READ));
    runtime.linkto = &system_data;
    assert(!permissions_file_access(&runtime, nullptr, IME_FILE_READ));
}

static PermissionPrompt await_prompt()
{
    PermissionPrompt p = {};
    for (unsigned i = 0; i < 2000; ++i)
    {
        if (permissions_prompt(&p)) return p;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(false && "permission queue timed out");
    return p;
}

static void tests()
{
    assert(user_type_permission_mask(XUT_Root) == 127);
    assert(user_type_permission_mask(XUT_System) == 127);
    assert(user_type_permission_mask(XUT_Admin) == 124);
    assert(user_type_permission_mask(XUT_Visitor) == 96);
    for (unsigned mask = 0; mask < 128; ++mask)
        assert(user_permission_mask(user_permissions_from_mask(mask)) == mask);
    process_control_block app, other;
    thread_control_block task{&app}, task2{&other};
    active_task = &task;
    permissions_set_backend(false);
    // Exhaustively check unavailable grants and the preservation of already-owned bits.
    for (unsigned existing = 0; existing < 128; ++existing)
        for (unsigned wanted = 0; wanted < 128; ++wanted)
        {
            custom(app.permission_user, existing);
            custom(login_user, 0);
            assert(permissions_request(wanted) == (int)(wanted & ~existing));
            assert(permissions_current_mask() == existing);
        }
    assert(permissions_lift((UserType)99) == -EINVAL);
    assert(permissions_request(128) == -EINVAL);
    custom(app.permission_user, XPERM_SR);
    custom(login_user, XPERM_W);
    assert(permissions_request(XPERM_SR | XPERM_R) == XPERM_R);
    assert(permissions_current_mask() == XPERM_SR);

    // Individual consent is ordered; unavailable SR never gets a dialog.
    custom(app.permission_user, 0);
    custom(login_user, XPERM_R | XPERM_W);
    permissions_set_backend(true);
    int result = -999;
    std::thread waiter([&] { active_task = &task; result = permissions_request(XPERM_R | XPERM_W | XPERM_SR); });
    auto first = await_prompt();
    assert(first.asking == XPERM_R);
    assert(permissions_modal_active());
    permissions_answer(first.token + 9999, true); // A forged/stale token grants nothing.
    assert(permissions_current_mask() == 0);
    permissions_answer(first.token, true);
    auto second = await_prompt();
    assert(second.asking == XPERM_W && second.token != first.token);
    permissions_answer(first.token, true);
    permissions_answer(second.token, false);
    waiter.join();
    assert(result == (XPERM_W | XPERM_SR));
    assert(permissions_current_mask() == XPERM_R);

    // Global FIFO: the second process cannot overtake any item of the first call.
    custom(app.permission_user, 0); custom(other.permission_user, 0); custom(login_user, 127);
    std::thread a([&] { active_task = &task; result = permissions_request(XPERM_R | XPERM_W); });
    first = await_prompt();
    std::thread b([&] { active_task = &task2; assert(permissions_request(XPERM_CS) == 0); });
    permissions_answer(first.token, true);
    second = await_prompt(); assert(second.pid == app.pid && second.asking == XPERM_W);
    permissions_answer(second.token, true);
    auto third = await_prompt(); assert(third.asking == XPERM_CS);
    permissions_answer(third.token, true);
    a.join(); b.join(); assert(result == 0);

    // A changed login invalidates outstanding consent but does not revoke existing SR.
    custom(app.permission_user, XPERM_SR);
    std::thread c([&] { active_task = &task; result = permissions_request(XPERM_SR | XPERM_SW); });
    first = await_prompt();
    UserInfo next_login; custom(next_login, 0);
    permissions_session_publish(&next_login);
    permissions_answer(first.token, true);
    c.join(); assert(result == XPERM_SW && permissions_current_mask() == XPERM_SR);

    // Fork credentials are copied, and subsequent account changes cannot mutate them.
    custom(login_user, XPERM_W); permissions_process_init(&other, nullptr);
    custom(next_login, XPERM_R); permissions_session_publish(&next_login);
    assert(mask_of(&other.permission_user) == XPERM_W);
    permissions_process_init(&app, &other);
    assert(mask_of(&app.permission_user) == XPERM_W);

    // Downgrades are explicit, and Custom comparisons use sets.
    app.permission_user.user_type = XUT_Root;
    assert(permissions_lift(XUT_Admin) == 0 && permissions_current_mask() == 124);
    assert(permissions_lift(XUT_Custom) == 0 && permissions_current_mask() == 124);
    assert(permissions_current_type() == XUT_Custom);
    assert(permissions_lift(XUT_Visitor) == 0 && permissions_current_mask() == 96);

    // Named elevations ask once, including System -> Root which has equal permission bits.
    custom(login_user, 127);
    app.permission_user.user_type = XUT_System;
    std::thread d([&] { active_task = &task; result = permissions_lift(XUT_Root); });
    first = await_prompt(); assert(!first.individual);
    permissions_answer(first.token, true);
    d.join(); assert(result == 0 && permissions_current_type() == XUT_Root);

    custom(app.permission_user, 0);
    std::thread e([&] { active_task = &task; result = permissions_lift(XUT_Admin); });
    first = await_prompt(); assert(first.asking == 124);
    permissions_process_exec(&app);
    permissions_answer(first.token, true);
    e.join(); assert(result == 124 && permissions_current_mask() == 0);

    // Category permissions are independent; cwd never widens the application tree.
    Node root{nullptr, file_dir, "/"}, ordinary{&root, 0, "/apps/probe/data"};
    rootdir = &root;
    strcpy(app.permission_directory, "/apps/probe");
    Node system{&root, file_dir, "/system"};
    Node system_data{&system, 0, "/system/config/private.dat"};
    Node own_settings{&root, 0, "/users/tester/settings.json"};
    Node other_settings{&root, 0, "/users/someone/settings.json"};
    Node home_data{&root, 0, "/users/tester/alarmclock.dat"};
    auto allowed = [&](Node *node, const char *path, int operation, uint8_t bits)
    {
        custom(app.permission_user, bits);
        permissions_clear_file_error();
        return permissions_file_access(node, path, operation);
    };
    assert(allowed(&ordinary, nullptr, IME_FILE_READ, XPERM_R));
    assert(!allowed(&ordinary, nullptr, IME_FILE_WRITE, XPERM_R));
    assert(allowed(&ordinary, nullptr, IME_FILE_WRITE, XPERM_W));
    assert(!allowed(&ordinary, nullptr, IME_FILE_READ, XPERM_W));
    assert(!allowed(&ordinary, nullptr, IME_FILE_READ_WRITE, XPERM_W));
    assert(!allowed(&ordinary, nullptr, IME_FILE_READ, XPERM_NV));
    assert(allowed(&own_settings, nullptr, IME_FILE_READ_WRITE, XPERM_CS));
    for (unsigned bits = 0; bits <= XPERM_ALL; ++bits)
    {
        for (int operation : {IME_FILE_READ, IME_FILE_STAT, IME_FILE_LIST, IME_FILE_EXPORT})
            assert(allowed(&own_settings, nullptr, operation, bits));
        for (int operation : {IME_FILE_WRITE, IME_FILE_REMOVE, IME_FILE_READ_WRITE})
            assert(allowed(&own_settings, nullptr, operation, bits) == ((bits & XPERM_CS) != 0));
        assert(!allowed(&other_settings, nullptr, IME_FILE_READ, bits));
        assert(!allowed(&other_settings, nullptr, IME_FILE_WRITE, bits));
    }
    assert(!allowed(&other_settings, nullptr, IME_FILE_READ, XPERM_ALL));
    assert(!allowed(&home_data, nullptr, IME_FILE_READ, XPERM_R));
    assert(allowed(&home_data, nullptr, IME_FILE_READ_WRITE, XPERM_NV));
    assert(allowed(&system, nullptr, IME_FILE_LIST, XPERM_SV));
    assert(!allowed(&system_data, nullptr, IME_FILE_READ, XPERM_SV));
    assert(allowed(&system_data, nullptr, IME_FILE_READ, XPERM_SR));
    assert(allowed(&system_data, nullptr, IME_FILE_WRITE, XPERM_SW));
    assert(!allowed(&system_data, nullptr, IME_FILE_READ_WRITE, XPERM_SW));
    assert(!allowed(nullptr, "/EFI/BOOT/BOOTX64.EFI", IME_FILE_WRITE, XPERM_NV));
    assert(allowed(nullptr, "/efi/boot/BOOTX64.EFI", IME_FILE_WRITE, XPERM_SW));
    assert(allowed(nullptr, "/system/resources/font/XJ380F.ttf", IME_FILE_READ_WRITE, XPERM_NV));
    for (unsigned bits = 0; bits <= XPERM_ALL; ++bits)
    {
        for (const char *path : {"/system/resources", "/SYSTEM/RESOURCES/icon/folder.png",
                                 "/system/resources/font/XJ380F.ttf", "/system/resources-extra/a",
                                 "/etc", "/ETC/ssl/certs/ca-certificates.crt", "/etc/nested/settings.conf",
                                 "/lib", "/lib64/ld-linux-x86-64.so.2", "/usr/lib/libc.so.6",
                                 "/usr/lib64/glibc-hwcaps/libm.so.6"})
        {
            for (int operation : {IME_FILE_READ, IME_FILE_LIST, IME_FILE_STAT, IME_FILE_EXPORT})
                assert(allowed(nullptr, path, operation, bits));
            for (int operation : {IME_FILE_WRITE, IME_FILE_REMOVE, IME_FILE_READ_WRITE})
                assert(allowed(nullptr, path, operation, bits) == ((bits & XPERM_NV) != 0));
        }
    }
    assert(!allowed(nullptr, "/system/resources/../config/private.dat", IME_FILE_READ, 0));
    assert(!allowed(nullptr, "/system/resource/icon/folder.png", IME_FILE_READ, 0));
    assert(!allowed(nullptr, "/etc/../config/README.md", IME_FILE_READ, 0));
    assert(!allowed(nullptr, "/etcetera/settings.conf", IME_FILE_READ, 0));
    assert(!allowed(nullptr, "/library/private", IME_FILE_READ, 0));
    assert(!allowed(nullptr, "/usr/library/private", IME_FILE_READ, 0));
    assert(!allowed(nullptr, "/system/resources/icon/folder.png", IME_FILE_MOUNT, XPERM_ALL));
    Node iso_mount{&root, file_dir, "/mnt/disc"};
    assert(allowed(&iso_mount, nullptr, IME_FILE_MOUNT, XPERM_CS | XPERM_NV));
    assert(!allowed(&iso_mount, nullptr, IME_FILE_MOUNT, XPERM_CS));
    assert(!allowed(&iso_mount, nullptr, IME_FILE_MOUNT, XPERM_NV));
    Node mount_root{&root, file_dir, "/mnt"}, mount_prefix{&root, file_dir, "/mnt-other/disc"};
    assert(!allowed(&mount_root, nullptr, IME_FILE_MOUNT, XPERM_ALL));
    assert(!allowed(&mount_prefix, nullptr, IME_FILE_MOUNT, XPERM_ALL));
    task.permission_profile_owner = "tester";
    assert(!allowed(&iso_mount, nullptr, IME_FILE_MOUNT, XPERM_ALL));
    task.permission_profile_owner = nullptr;
    assert(allowed(nullptr, "/system/resources-extra/a", IME_FILE_READ, XPERM_NV));
    assert(allowed(nullptr, "/config/README.md", IME_FILE_READ, XPERM_NV));
    assert(!allowed(nullptr, "/config/network/settings.0.conf", IME_FILE_READ, XPERM_NV));
    assert(!allowed(nullptr, "/config/network/wifi.0.cfg", IME_FILE_READ, XPERM_ALL));
    assert(!allowed(nullptr, "/CONFIG/NETWORK/WIFI.1.CFG", IME_FILE_WRITE, XPERM_ALL));
    assert(!allowed(nullptr, "/config/network/settings.0.conf", IME_FILE_WRITE, XPERM_ALL));
    assert(!allowed(nullptr, "/CONFIG/NETWORK/new", IME_FILE_READ_WRITE, XPERM_ALL));
    assert(allowed(nullptr, "/config/network-extra/new", IME_FILE_WRITE, XPERM_NV));
    Node config_root{&root, file_dir, "/config"}, network_root{&config_root, file_dir, "/config/network"};
    Node network_file{&network_root, 1, "/config/network/settings.0.conf"};
    assert(!allowed(&config_root, nullptr, IME_FILE_REMOVE, XPERM_ALL));
    assert(!allowed(&network_root, nullptr, IME_FILE_REMOVE, XPERM_ALL));
    assert(allowed(&config_root, nullptr, IME_FILE_WRITE, XPERM_NV));
    assert(allowed(&root, nullptr, IME_FILE_WRITE, XPERM_NV));
    assert(allowed(nullptr, "/systematic/data", IME_FILE_READ, XPERM_NV));
    assert(!allowed(nullptr, "/SYSTEM/MOD/a.sys", IME_FILE_WRITE, XPERM_NV));
    Node home{&root, file_dir, "/users/tester"}; task.cwd = &home;
    assert(!allowed(nullptr, "ordinary.txt", IME_FILE_WRITE, XPERM_W));
    task.cwd = &root;
    assert(allowed(nullptr, "/apps/probe/nested/../saved.txt", IME_FILE_WRITE, XPERM_W));
    assert(!allowed(nullptr, "/apps/probe/../../EFI/boot/a", IME_FILE_WRITE, XPERM_W));
    alias_parent = &system;
    assert(!allowed(nullptr, "/alias/new", IME_FILE_WRITE, XPERM_NV));
    assert(allowed(nullptr, "/alias/new", IME_FILE_WRITE, XPERM_SW));
    custom(app.permission_user, XPERM_SW | XPERM_NV | XPERM_SV);
    assert(permissions_file_move(&system_data, "/system/config/renamed.dat"));
    assert(!permissions_file_move(&system_data, "/tmp/exported.dat"));
    assert(!permissions_file_move(&system, "/tmp/exported-system"));
    custom(app.permission_user, XPERM_SW | XPERM_NV | XPERM_SR);
    assert(permissions_file_move(&system_data, "/tmp/exported.dat"));
    assert(!permissions_file_link(&system_data, "/tmp/linked.dat"));
    assert(permissions_file_link(&system_data, "/system/config/linked.dat"));
    assert(!permissions_file_link(&own_settings, "/tmp/linked-settings.json"));
    custom(app.permission_user, XPERM_ALL);
    assert(!permissions_file_link(&home_data, "/system/resources/private-link"));
    assert(!permissions_file_link(&ordinary, "/system/resources/app-link"));
    assert(!permissions_file_link(&home_data, "/etc/private-link"));
    assert(!permissions_file_link(&ordinary, "/etc/app-link"));
    assert(!permissions_file_link(&own_settings, "/etc/settings-link"));
    Node resource{&root, 0, "/system/resources/icon/folder.png"};
    assert(!permissions_file_link(&resource, "/tmp/shared-link"));
    assert(permissions_file_link(&resource, "/system/resources/icon/another.png"));
    Node resource_alias{&root, 0, "/system/resources/hidden-link", &system_data};
    assert(!allowed(&resource_alias, nullptr, IME_FILE_READ, 0));
    custom(app.permission_user, XPERM_W | XPERM_NV);
    assert(permissions_file_move(&ordinary, "/apps/probe/renamed.dat"));
    assert(!permissions_file_move(&ordinary, "/tmp/exported.dat"));
    Node account{&root, file_dir, "/users/someone"};
    custom(app.permission_user, XPERM_ALL);
    assert(!permissions_file_move(&network_file, "/tmp/profile"));
    assert(!permissions_file_move(&network_root, "/tmp/network"));
    assert(!permissions_file_move(&config_root, "/tmp/config"));
    assert(!permissions_file_move(&ordinary, "/config/network/replaced"));
    assert(!permissions_file_link(&network_file, "/tmp/linked-profile"));
    assert(!permissions_file_link(&ordinary, "/config/network/linked-profile"));
    assert(!permissions_file_move(&account, "/tmp/renamed-account"));
    Node hardlink{&root, 0, "/tmp/linked.dat", &system_data};
    assert(!allowed(&hardlink, nullptr, IME_FILE_WRITE, XPERM_NV | XPERM_SR));
    assert(allowed(&hardlink, nullptr, IME_FILE_READ, XPERM_NV | XPERM_SR));
    assert(allowed(&hardlink, nullptr, IME_FILE_REMOVE, XPERM_NV));
    Node disk{&root, file_block, "/dev/disk"};
    assert(!allowed(&disk, nullptr, IME_FILE_WRITE, XPERM_W));
    task.ime_storage_depth = 1;
    assert(allowed(&disk, nullptr, IME_FILE_READ_WRITE, 0));
    task.ime_storage_depth = 0;
    Node anonymous{nullptr, file_pipe, "pipe0"};
    Node named_pipe{&root, file_pipe, "/pipe/named"};
    assert(allowed(&anonymous, nullptr, IME_FILE_READ_WRITE, 0));
    assert(!allowed(&named_pipe, nullptr, IME_FILE_READ_WRITE, 0));
    {
        PermissionProfileScope scope("someone");
        assert(allowed(&other_settings, nullptr, IME_FILE_READ_WRITE, 0));
        assert(!allowed(&own_settings, nullptr, IME_FILE_READ_WRITE, XPERM_ALL));
        assert(!allowed(&system_data, nullptr, IME_FILE_READ_WRITE, XPERM_ALL));
        assert(allowed(nullptr, "/system/config/language.dat", IME_FILE_READ, 0));
        assert(!allowed(nullptr, "/system/config/language.dat", IME_FILE_WRITE, XPERM_ALL));
    }
    assert(task.permission_profile_owner == nullptr);
    char dir[128];
    assert(permissions_executable_directory(&ordinary, dir, sizeof(dir)) == 0);
    assert(strcmp(dir, "/apps/probe") == 0);
    permissions_process_exec(&app, "/apps/new");
    assert(!allowed(&ordinary, nullptr, IME_FILE_READ, XPERM_R));
    strcpy(app.permission_directory, "/apps/probe");
    permissions_set_folder_policy([](pcb_t, const char *, int) { return XFD_CONFIRM; });
    assert(!allowed(&home_data, nullptr, IME_FILE_READ, XPERM_NV));
    assert(permissions_file_error() == EAGAIN);
    assert(allowed(&ordinary, nullptr, IME_FILE_READ, XPERM_R));
    assert(!allowed(&system_data, nullptr, IME_FILE_READ, XPERM_NV));
    assert(allowed(&resource, nullptr, IME_FILE_READ, 0));
    assert(allowed(nullptr, "/system/resources", IME_FILE_LIST, 0));
    assert(allowed(nullptr, "/etc/ssl/cert.pem", IME_FILE_READ, 0));
    assert(allowed(&own_settings, nullptr, IME_FILE_READ, 0));
    permissions_set_folder_policy(nullptr);
    permissions_set_backend(false);
    assert(requests == nullptr && tail == nullptr && !permissions_modal_active());
}

static void test_path_preflights()
{
    process_control_block app;
    thread_control_block task{&app};
    active_task = &task;
    custom(app.permission_user, XPERM_R | XPERM_W);
    Node root{nullptr, file_dir, "/"};
    Node own{&root, file_dir, "/apps/probe"};
    Node ordinary{&own, 0, "/apps/probe/data.txt"};
    Node system{&root, file_dir, "/system"};
    Node protected_file{&system, 0, "/system/data.txt"};
    Node resource{&root, 0, "/system/resources/icon/folder.png"};
    Node external{&root, 0, "/tmp/external.txt"};
    Node etc{&root, file_dir, "/etc"};
    Node etc_config{&etc, 0, "/etc/example.conf"};
    Node settings{&root, 0, "/users/tester/settings.json"};
    Node foreign{&root, 0, "/users/another/settings.json"};
    Node hardlink{&own, 0, "/apps/probe/link", &protected_file};
    Node directory_alias{&root, file_dir, "/system/real"};
    Node *nodes[] = {&root, &own, &ordinary, &system, &protected_file, &resource, &external, &etc, &etc_config,
                     &settings, &foreign, &hardlink};
    memcpy(query_nodes, nodes, sizeof(nodes));
    rootdir = &root;
    alias_parent = nullptr;
    task.cwd = &own;
    assert(permissions_query_file_access("data.txt", XFA_READ | XFA_WRITE) == 0);
    assert(permissions_query_file_access("/system", XFA_LIST) == XPERM_SV);
    assert(permissions_query_file_access("/system", XFA_READ | XFA_EXPORT) == XPERM_SR);
    assert(permissions_query_file_access(protected_file.path, XFA_READ) == XPERM_SR);
    assert(permissions_query_file_access(protected_file.path, XFA_WRITE) == XPERM_SW);
    assert(permissions_query_file_access(protected_file.path, XFA_READ | XFA_STAT) == (XPERM_SR | XPERM_SV));
    custom(app.permission_user, 0);
    assert(permissions_query_file_access(resource.path, XFA_READ | XFA_LIST | XFA_STAT) == 0);
    assert(permissions_query_file_access(resource.path, XFA_READ | XFA_EXPORT) == 0);
    assert(permissions_request_file_access(resource.path, XFA_READ) == 0 && !permissions_modal_active());
    assert(permissions_query_file_access(resource.path, XFA_READ | XFA_WRITE) == XPERM_NV);
    assert(permissions_query_file_access(resource.path, XFA_REMOVE) == XPERM_NV);
    assert(permissions_query_file_access(etc.path, XFA_LIST | XFA_STAT) == 0);
    assert(permissions_query_file_access(etc_config.path, XFA_READ | XFA_STAT) == 0);
    assert(permissions_request_file_access(etc_config.path, XFA_READ) == 0 && !permissions_modal_active());
    assert(permissions_query_file_access(etc_config.path, XFA_WRITE) == XPERM_NV);
    assert(permissions_query_file_access(settings.path, XFA_READ | XFA_STAT) == 0);
    assert(permissions_request_file_access(settings.path, XFA_READ) == 0 && !permissions_modal_active());
    assert(permissions_query_file_access(settings.path, XFA_WRITE) == XPERM_CS);
    assert(permissions_query_file_access(settings.path, XFA_REMOVE) == XPERM_CS);
    custom(app.permission_user, XPERM_R | XPERM_W);
    assert(permissions_query_file_access(external.path, XFA_READ) == XPERM_NV);
    assert(permissions_query_file_access(settings.path, XFA_READ | XFA_WRITE) == XPERM_CS);
    assert(permissions_query_file_access(foreign.path, XFA_READ) == -EACCES);
    assert(permissions_query_file_access(hardlink.path, XFA_READ) == XPERM_SR);
    assert(permissions_query_file_access(hardlink.path, XFA_REMOVE) == 0);
    assert(permissions_query_file_access("new/child.txt", XFA_WRITE | XFA_CREATE) == 0);
    assert(permissions_query_file_access("/system/new/child.txt", XFA_WRITE | XFA_CREATE) == XPERM_SW);
    assert(permissions_query_file_access("/system/new/child.txt", XFA_READ | XFA_WRITE | XFA_CREATE) ==
           (XPERM_SR | XPERM_SW));
    assert(permissions_query_file_access(ordinary.path, XFA_WRITE | XFA_CREATE | XFA_EXCLUSIVE) == -EEXIST);
    assert(permissions_query_file_access("missing", XFA_READ) == -ENOENT);
    assert(permissions_query_file_access("data.txt/child", XFA_WRITE | XFA_CREATE) == -ENOTDIR);
    assert(permissions_query_file_access("data.txt", 0) == -EINVAL);
    assert(permissions_query_file_access("data.txt", XFA_CREATE) == -EINVAL);
    assert(permissions_query_file_access("data.txt", 256) == -EINVAL);
    alias_parent = &directory_alias;
    char resolved[128];
    assert(permissions_query_file_access("/alias/new/child.txt", XFA_WRITE | XFA_CREATE,
                                         resolved, sizeof(resolved)) == XPERM_SW);
    assert(!strcmp(resolved, "/system/real/new/child.txt"));
    alias_parent = nullptr;

    custom(login_user, XPERM_NV); // Existing SR survives the session's lower ceiling.
    custom(app.permission_user, XPERM_R | XPERM_W | XPERM_SR);
    permissions_set_backend(true);
    int answer = -999;
    std::thread denied([&] { active_task = &task; answer = permissions_request_file_access(external.path, XFA_READ); });
    PermissionPrompt prompt = await_prompt();
    assert(prompt.asking == XPERM_NV && !strcmp(prompt.resource, external.path));
    permissions_answer(prompt.token, false);
    denied.join();
    assert(answer == XPERM_NV && permissions_current_mask() == (96 | XPERM_SR));
    // A caller may limit an automatic retry to previously unattempted bits.
    assert(permissions_request_file_access(external.path, XFA_READ, 0) == XPERM_NV);
    assert(!permissions_modal_active());
    std::thread approved([&] { active_task = &task; answer = permissions_request_file_access(external.path, XFA_READ); });
    prompt = await_prompt();
    permissions_answer(prompt.token, true);
    approved.join();
    assert(answer == 0 && permissions_current_mask() == (96 | XPERM_SR | XPERM_NV));
    assert(permissions_request_file_access(protected_file.path, XFA_WRITE) == XPERM_SW);
    assert(!permissions_modal_active()); // Session has no SW; no impossible prompt.
    permissions_set_backend(false);
    memset(query_nodes, 0, sizeof(query_nodes));
    rootdir = nullptr;
}

int main()
{
    test_launch_credentials_and_picker();
    tests();
    test_path_preflights();
    process_control_block account_process;
    thread_control_block account_task{&account_process};
    active_task = &account_task;
    custom(account_process.permission_user, XPERM_ALL);
    for (const char *path : {"/system/config/usereg.dat", "/system/config/usereg.dat.pending",
                             "/system/config/usereg.dat.commit"})
        for (int operation : {IME_FILE_READ, IME_FILE_WRITE, IME_FILE_READ_WRITE, IME_FILE_REMOVE, IME_FILE_STAT})
            assert(!path_access(path, false, operation, XPERM_ALL, "tester", "/", &account_process));
    assert(!path_access("/system/config", true, IME_FILE_REMOVE, XPERM_ALL, "tester", "/", &account_process));
    puts("permission origins, picker isolation, policy, FIFO, consent and lifecycle tests passed");
}
