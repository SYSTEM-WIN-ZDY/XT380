// Included once as host adapters and once as the actual test program.
#ifdef SPECIAL_PERMISSION_ADAPTERS
enum { MUTEX_UNLOCKED };
struct mutex_t
{
    spin_t lock;
    int state;
    tcb_t owner;
    void *wait_queue;
    size_t rcc;
    bool rec;
    std::mutex actual = {};
};
static int mutex_lock_recoverable(mutex_t *mutex)
{
    assert(!locked);
    mutex->actual.lock();
    mutex->owner = active_task;
    return 0;
}
static void mutex_unlock(mutex_t *mutex) { mutex->owner = nullptr; mutex->actual.unlock(); }
static bool mutex_abort_for_process(mutex_t *, pcb_t) { return false; }
static std::map<std::string, std::unique_ptr<Node>> disk;
static int fail_primary_step = -1;
static unsigned writes;
static Node *add_node(const char *path, bool directory)
{
    auto node = std::make_unique<Node>();
    node->type = directory ? file_dir : 0;
    Node *raw = node.get();
    auto inserted = disk.emplace(path, std::move(node));
    assert(inserted.second);
    raw->path = inserted.first->first.c_str();
    return raw;
}
static Node *vfs_open(const char *path)
{
    assert(!locked);
    active_task->file_access_error = 0;
    if (alias_parent && !strcmp(path, "/alias")) return alias_parent;
    auto found = disk.find(path);
    if (found != disk.end()) return found->second.get();
    for (Node *node : query_nodes) if (node && !strcmp(node->path, path)) return node;
    // Real FAT may leave errno clear for a missing name.
    active_task->file_access_error = 0;
    return nullptr;
}
static int vfs_close(Node *) { assert(!locked); ++closed_nodes; return 0; }
static int vfs_mkdir(const char *path) { assert(active_task->ime_config_depth); add_node(path, true); return 0; }
static int vfs_mkfile(const char *path) { assert(active_task->ime_config_depth); add_node(path, false); return 0; }
static int vfs_resize(Node *node, size_t bytes)
{
    assert(!locked && active_task->ime_config_depth);
    node->data.resize(bytes);
    node->size = bytes;
    return 0;
}
static size_t vfs_write(Node *node, void *buffer, size_t offset, size_t bytes)
{
    assert(!locked && active_task->ime_config_depth && offset + bytes <= node->data.size());
    ++writes;
    bool fail = !strstr(node->path, ".backup") && fail_primary_step >= 0 && fail_primary_step-- == 0;
    if (fail) { fail_primary_step = -1; --bytes; }
    memcpy(node->data.data() + offset, buffer, bytes);
    return bytes;
}
static size_t vfs_read(Node *node, void *buffer, size_t offset, size_t bytes)
{
    assert(!locked && active_task->ime_config_depth && offset + bytes <= node->data.size());
    memcpy(buffer, node->data.data() + offset, bytes);
    return bytes;
}
static bool ext4fs_owns_node(Node *) { return false; }
static int ext4fs_sync(Node *) { return 0; }
#else
#include "special_base.inc"

static void owner(pcb_t process, const char *user, const char *executable)
{
    strcpy(process->permission_user.name, user);
    process->permission_user.user_type = XUT_Visitor;
    process->exe_path = const_cast<char *>(executable);
}

static PermissionPrompt pending()
{
    PermissionPrompt prompt;
    for (unsigned i = 0; i < 3000; ++i)
    {
        if (permissions_prompt(&prompt)) return prompt;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(false && "expected consent dialog");
    return {};
}

static int request(tcb_t task, uint64_t id, bool approve)
{
    int result = -999;
    std::thread worker([&] { active_task = task; result = permissions_request_special(id); });
    PermissionPrompt prompt = pending();
    assert(prompt.special_id == id && prompt.pid == task->parent_group->pid);
    assert(!strcmp(prompt.user, task->parent_group->permission_user.name));
    assert(!strcmp(prompt.resource, "/users/alice/picture"));
    permissions_answer(prompt.token, approve);
    worker.join();
    assert(!permissions_modal_active());
    return result;
}

static void reboot_cache()
{
    assert(!requests);
    while (stores)
    {
        UserStore *next = stores->next;
        free(stores->data);
        free(stores);
        stores = next;
    }
}

int main()
{
    process_control_block process;
    thread_control_block task{&process};
    active_task = &task;
    owner(&process, "alice", "/apps/album/album.elf");
    login_user = process.permission_user;
    permissions_set_backend(true);
    rootdir = add_node("/", true);
    add_node("/system", true);
    add_node("/system/config", true);
    add_node("/users", true);
    Node *home = add_node("/users/alice", true);
    Node *album = add_node("/users/alice/picture", true);
    Node *photo = add_node("/users/alice/picture/a.png", false);
    add_node("/users/bob", true);
    Node *foreign = add_node("/users/bob/picture/a.png", false);
    task.cwd = home;
    assert(permissions_request_special(0) == -EINVAL);
    assert(permissions_request_special(4) == -EINVAL);
    assert(permissions_request_special(~0ULL) == -EINVAL);
    assert(!permissions_file_access(photo, nullptr, IME_FILE_READ));
    process.permission_user.user_type = XUT_Root;
    assert(!permissions_file_access(photo, nullptr, IME_FILE_READ));
    assert(!permissions_file_access(foreign, nullptr, IME_FILE_READ));
    process.permission_user.user_type = XUT_Visitor;
    assert(request(&task, XSPT_ReadPicture, true) == 0);
    assert(permissions_current_mask() == 96);
    assert(permissions_file_access(photo, nullptr, IME_FILE_READ));
    assert(permissions_file_access(album, nullptr, IME_FILE_LIST));
    assert(!permissions_file_access(photo, nullptr, IME_FILE_WRITE));
    assert(!permissions_file_access(photo, nullptr, IME_FILE_REMOVE));
    unsigned before = writes;
    assert(permissions_request_special(XSPT_ReadPicture) == 0 && writes == before);
    assert(request(&task, XSPT_WritePicture, false) == -EACCES);
    assert(permissions_request_special(XSPT_WritePicture) == -EACCES);
    reboot_cache();
    assert(special_permissions_load_user("alice") == 0);
    assert(permissions_request_special(XSPT_ReadPicture) == 0);
    assert(permissions_request_special(XSPT_WritePicture) == -EACCES);
    assert(permissions_file_access(photo, nullptr, IME_FILE_READ));
    owner(&process, "alice", "/apps/different/album.elf");
    assert(!permissions_file_access(photo, nullptr, IME_FILE_READ));
    assert(request(&task, XSPT_DeletePicture, true) == 0);
    assert(permissions_file_access(photo, nullptr, IME_FILE_REMOVE));
    assert(!permissions_file_access(photo, nullptr, IME_FILE_WRITE));
    assert(!permissions_file_access(photo, nullptr, IME_FILE_READ));
    assert(!permissions_file_access(foreign, nullptr, IME_FILE_REMOVE));
    owner(&process, "bob", "/apps/album/album.elf");
    assert(special_permissions_load_user("bob") == 0);
    assert(!permissions_file_access(photo, nullptr, IME_FILE_READ));
    assert(!permissions_file_access(foreign, nullptr, IME_FILE_READ));
    owner(&process, "alice", "/apps/concurrent/concurrent.elf");
    thread_control_block other_task{&process}; other_task.tid = 2;
    int a = -999, b = -999;
    std::thread first([&] { active_task = &task; a = permissions_request_special(XSPT_WritePicture); });
    PermissionPrompt prompt = pending();
    std::thread second([&] { active_task = &other_task; b = permissions_request_special(XSPT_WritePicture); });
    for (unsigned i = 0; i < 3000 && __atomic_load_n(&outstanding_requests, __ATOMIC_ACQUIRE) < 2; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(__atomic_load_n(&outstanding_requests, __ATOMIC_ACQUIRE) == 2);
    permissions_answer(prompt.token, true);
    first.join(); second.join();
    assert(a == 0 && b == 0 && !permissions_prompt(&prompt));
    assert(permissions_file_access(photo, nullptr, IME_FILE_WRITE));
    assert(!permissions_file_access(photo, nullptr, IME_FILE_READ_WRITE));
    assert(permissions_query_file_access("/users/alice/picture/new.txt", XFA_WRITE | XFA_CREATE) == 0);
    assert(!permissions_file_link(photo, "/tmp/copied.png"));
    assert(!permissions_file_move(album, "/tmp/copied-album"));
    process.permission_user.user_type = XUT_Root;
    Node *database = vfs_open("/system/config/user/alice/permission.dat");
    assert(database);
    for (int operation : {IME_FILE_READ, IME_FILE_WRITE, IME_FILE_REMOVE, IME_FILE_READ_WRITE})
        assert(!permissions_file_access(database, nullptr, operation));
    assert(!permissions_file_move(vfs_open("/system/config"), "/tmp/moved-config"));
    assert(!permissions_file_access(nullptr, "/system/config/user/alice/permission.dat.backup", IME_FILE_WRITE));
    process.permission_user.user_type = XUT_Visitor;
    // A failed save grants nothing, including after reboot with a torn primary.
    for (int step = 0; step < 4; ++step)
    {
        char executable[128];
        snprintf(executable, sizeof(executable), "/apps/failure-%d/failure.elf", step);
        owner(&process, "alice", executable);
        fail_primary_step = step;
        assert(request(&task, XSPT_ReadPicture, true) == -EIO);
        assert(!permissions_file_access(photo, nullptr, IME_FILE_READ));
        reboot_cache();
        assert(special_permissions_load_user("alice") == 0);
        assert(!permissions_file_access(photo, nullptr, IME_FILE_READ));
    }
    owner(&process, "alice", "/apps/failed/failed.elf");
    assert(request(&task, XSPT_ReadPicture, true) == 0);
    // Native file preflights request special capabilities before ordinary NV.
    owner(&process, "alice", "/apps/preflight/preflight.elf");
    std::thread preflight([&] {
        active_task = &task;
        a = permissions_request_file_access(photo->path, XFA_READ);
    });
    prompt = pending();
    assert(prompt.special_id == XSPT_ReadPicture);
    permissions_answer(prompt.token, true);
    preflight.join();
    assert(a == 0 && permissions_current_mask() == 96);
    // Ordinary and special consent are one FIFO, including remembered refusal.
    owner(&process, "alice", "/apps/mixed/mixed.elf");
    login_user.user_type = XUT_Root;
    std::thread ordinary([&] { active_task = &task; a = permissions_request(XPERM_NV); });
    prompt = pending();
    assert(!prompt.special_id && prompt.asking == XPERM_NV);
    std::thread special([&] { active_task = &other_task; b = permissions_request_special(XSPT_ReadPicture); });
    for (unsigned i = 0; i < 3000 && __atomic_load_n(&outstanding_requests, __ATOMIC_ACQUIRE) < 2; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(__atomic_load_n(&outstanding_requests, __ATOMIC_ACQUIRE) == 2);
    permissions_answer(prompt.token, true);
    prompt = pending();
    assert(prompt.special_id == XSPT_ReadPicture);
    permissions_answer(prompt.token, false);
    ordinary.join(); special.join();
    assert(a == 0 && b == -EACCES && permissions_current_mask() == 104);
    assert(permissions_request_special(XSPT_ReadPicture) == -EACCES);
    assert(!permissions_file_access(photo, nullptr, IME_FILE_READ));
    // An owner change invalidates unanswered consent and persists no decision.
    owner(&process, "alice", "/apps/cancelled/cancelled.elf");
    std::thread cancelled([&] { active_task = &task; a = permissions_request_special(XSPT_ReadPicture); });
    prompt = pending();
    UserInfo changed = login_user; strcpy(changed.name, "bob");
    permissions_session_publish(&changed);
    permissions_answer(prompt.token, true);
    cancelled.join();
    assert(a == -ESTALE && special_permissions_cached("alice", process.exe_path, XSPT_ReadPicture) == 0);
    // Structurally corrupt snapshots fail closed, even with ordinary Root.
    reboot_cache();
    database->data[0] ^= 1;
    Node *backup = vfs_open("/system/config/user/alice/permission.dat.backup");
    backup->data[0] ^= 1;
    assert(special_permissions_load_user("alice") == -EIO);
    assert(!permissions_file_access(photo, nullptr, IME_FILE_READ));
    assert(!task.ime_config_depth && !other_task.ime_config_depth && !locked);
    puts("special grants/refusals persist; independent scopes, priority, FIFO deduplication and failed writes pass");
}
#endif
