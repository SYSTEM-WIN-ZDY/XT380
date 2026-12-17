#include <string>
#include "settings_base.inc"
#include <ime_utf8.h>
#include <xhighlight.h>

static std::atomic<uint64_t> clock_ns{10000000000ULL};
static uint64_t nanoTime() { assert(!locked); return clock_ns; }
static std::mutex post_lock;
static unsigned posts, logged_errors;
static uint32_t last_style;
static std::string last_text;
static int post_result, post_file_error;
static std::atomic<bool> block_post, entered_post, release_post;
static void write_serial_fmt(const char *, ...) { assert(!locked); ++logged_errors; }
static int highlight_notice_post(uint32_t style, const char *text)
{
    assert(!locked);
    {
        std::lock_guard<std::mutex> guard(post_lock);
        ++posts; last_style = style; last_text = text;
    }
    if (block_post)
    {
        entered_post = true;
        while (!release_post) std::this_thread::yield();
    }
    if (post_file_error) permissions_set_file_error(post_file_error);
    return post_result;
}
#include "settings_notice_production.inc"

using errno_t = int;
static constexpr int VFS_STATUS_SUCCESS = 0, VFS_STATUS_FAILED = -1;
struct ReadonlyTraversalGuard { bool ready() const { assert(!locked); return true; } };
static bool vfs_check_access(Node *node, const char *path, int operation)
{
    permissions_clear_file_error();
    return permissions_file_access(node, path, operation);
}
static void do_update(Node *) { assert(!locked); }
static size_t next_write = (size_t)-2;
static int resize_error, rename_error;
static size_t backend_writes;
static size_t backend_write(void *handle, void *, size_t offset, size_t size)
{
    assert(!locked);
    ++backend_writes;
    size_t result = next_write == (size_t)-2 ? size : next_write;
    if (result && result <= size)
    {
        Node *node = (Node *)handle;
        if (offset + result > node->size) node->size = offset + result;
    }
    return result;
}
static void backend_resize(void *handle, uint64_t size)
{
    assert(!locked);
    if (resize_error) permissions_set_file_error(resize_error);
    else ((Node *)handle)->size = size;
}
static int backend_rename(void *, const char *)
{
    assert(!locked);
    // FAT can leave the cached source path unchanged after a successful rename.
    return rename_error;
}
static struct
{
    size_t (*write)(void *, void *, size_t, size_t);
    void (*resize)(void *, uint64_t);
    int (*rename)(void *, const char *);
} callbacks{backend_write, backend_resize, backend_rename};
#define callbackof(node, member) (callbacks.member)
#include "settings_vfs.inc"
#undef callbackof

int main()
{
    process_control_block app;
    thread_control_block task{&app};
    active_task = &task;
    strcpy(app.permission_user.name, "tester");
    app.permission_user.user_type = XUT_Custom;
    app.permission_user.user_prms = user_permissions_from_mask(XPERM_ALL);
    strcpy(app.name, "Control Center");
    Node root{nullptr, file_dir, "/"}, home{&root, file_dir, "/users/tester"};
    Node settings{&home, 0, "/users/tester/settings.json"};
    Node ordinary{&root, 0, "/apps/probe/settings.json"};
    Node temporary{&root, 0, "/apps/probe/settings.tmp"};
    Node foreign{&root, 0, "/users/another/settings.json"};
    Node alias{&root, 0, "/tmp/alias.json", &settings};
    rootdir = &root;
    query_nodes[0] = &root; query_nodes[1] = &home;
    query_nodes[2] = &settings; query_nodes[3] = &ordinary;
    settings.handle = &settings; ordinary.handle = &ordinary; temporary.handle = &temporary; foreign.handle = &foreign;
    settings.size = 16;
    char data[8] = {};

    Node block{&root, file_block, "/users/tester/settings.json"};
    Node pipe{nullptr, file_pipe, "pipe0"};
    task.ime_storage_depth = 1;
    assert(permissions_file_change_begin(&block).pid == 0);
    assert(permissions_file_change_begin(&pipe).pid == 0);
    task.ime_storage_depth = 0;

    assert(vfs_write(&settings, data, 0, sizeof(data)) == sizeof(data));
    assert(posts == 1 && last_style == XHIGHLIGHT_ALERT && last_text == "系统设置被Control Center修改");
    assert(vfs_resize(&settings, 0) == 0);
    assert(vfs_write_fast(&settings, data, 0, sizeof(data)) == sizeof(data));
    assert(posts == 1); // One save's truncate and chunks merge.
    clock_ns += 2000000000ULL;
    assert(vfs_resize_fast(&settings, 2) == 0 && posts == 2);
    clock_ns += 2000000000ULL;
    assert(vfs_resize(&settings, 2) == 0 && posts == 2); // No size change.
    next_write = 0;
    assert(vfs_write(&settings, data, 0, 1) == 0 && posts == 2);
    next_write = (size_t)-1;
    assert(vfs_write_fast(&settings, data, 0, 1) == (size_t)-1 && posts == 2);
    next_write = (size_t)-2;
    resize_error = EIO;
    assert(vfs_resize(&settings, 0) == -EIO && posts == 2);
    assert(vfs_resize_fast(&settings, 0) == -EIO && posts == 2);
    resize_error = 0;

    app.permission_user.user_prms = user_permissions_from_mask(XPERM_R | XPERM_W);
    size_t before_writes = backend_writes;
    assert(vfs_write(&settings, data, 0, 1) == (size_t)-1 && posts == 2 && backend_writes == before_writes);
    assert(vfs_resize(&settings, 0) == -1 && posts == 2);
    app.permission_user.user_prms = user_permissions_from_mask(XPERM_ALL);
    assert(vfs_write(&foreign, data, 0, 1) == (size_t)-1 && posts == 2);
    assert(vfs_write(&ordinary, data, 0, 1) == 1 && posts == 2);
    {
        PermissionProfileScope profile("tester");
        assert(vfs_write(&settings, data, 0, 1) == 1 && posts == 2);
    }
    task.ime_config_depth = 1;
    assert(vfs_write(&settings, data, 0, 1) == 1 && posts == 2);
    task.ime_config_depth = 0;
    task.task_level = 0;
    assert(vfs_write(&settings, data, 0, 1) == 1 && posts == 2);
    task.task_level = TASK_APPLICATION_LEVEL;

    assert(vfs_rename(&temporary, settings.path) == 0 && posts == 3);
    clock_ns += 2000000000ULL;
    assert(vfs_rename(&settings, settings.path) == 0 && posts == 3);
    rename_error = -EIO;
    assert(vfs_rename(&temporary, settings.path) == -EIO && posts == 3);
    rename_error = 0;
    assert(vfs_rename(&temporary, "/apps/probe/elsewhere.json") == 0 && posts == 3);

    PermissionFileChange snapshot = permissions_file_change_begin(&alias);
    strcpy(app.name, "New executable"); app.pid = 100;
    settings.path = "/tmp/renamed-away"; // A later rename cannot hide the captured settings write.
    permissions_file_changed(snapshot);
    assert(posts == 4 && last_text == "系统设置被Control Center修改");
    settings.path = "/users/tester/settings.json";
    next_write = 2; // A partial write still changes settings data.
    assert(vfs_write(&settings, data, 0, sizeof(data)) == 2 && posts == 5);
    next_write = (size_t)-2;

    clock_ns += 2000000000ULL;
    post_result = -EAGAIN;
    assert(vfs_write(&settings, data, 0, 1) == 1 && posts == 6 && logged_errors == 1);
    post_result = 0;
    post_file_error = EBUSY;
    assert(vfs_write(&settings, data, 0, 1) == 1 && posts == 7 && permissions_file_error() == 0);
    post_file_error = 0;
    assert(vfs_write(&settings, data, 0, 1) == 1 && posts == 7);

    app.pid = 101; strcpy(app.name, "Two threads");
    PermissionFileChange concurrent = permissions_file_change_begin(&settings);
    block_post = true;
    std::thread first([&] { active_task = &task; permissions_file_changed(concurrent); });
    for (unsigned i = 0; i < 2000 && !entered_post; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(entered_post);
    permissions_file_changed(concurrent);
    release_post = true; first.join(); block_post = false;
    assert(posts == 8); // Same writer cannot enqueue duplicate concurrent notices.
    app.pid = 102; app.name[0] = (char)0xff; app.name[1] = 0;
    permissions_file_changed(permissions_file_change_begin(&settings));
    assert(posts == 9 && last_text == "系统设置被应用程序修改");
    puts("Successful writes, truncation/replacement, caller snapshots, ALERT coalescing and failure isolation passed");
}
