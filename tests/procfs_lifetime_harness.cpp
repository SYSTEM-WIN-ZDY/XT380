// SPDX-License-Identifier: Apache-2.0
// Actual VFS, FD registry and procfs lifecycle bodies; platform/metrics seams.
#define VFS_TEST_REAL_FD_STATE 1
#include <cstddef>
#include <cstdint>
#include "linux_pid_namespace.h"
#include "linux_task_identity.h"
struct LinuxCredential;
struct LinuxUserNamespace;
#include "linux_user_namespace.h"
#include "vfs_fixture.inc"
#include <dirent.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>
#include <fcntl.h>

template <class... Values> static void unused_values(const Values &...) {}
#define UNUSED(...) unused_values(__VA_ARGS__)
int vfs_prune_child(vfs_node_t parent, vfs_node_t child, unsigned held_references = 0,
                    bool require_unvisited = false);
struct lock_node { void *data; lock_node *next, *prev; size_t index; };
struct lock_queue
{
    lock_node *head = nullptr, *tail = nullptr, *rr_cursor = nullptr;
    spin_t lock;
    size_t size = 0, next_index = 0;
};
struct process
{
    uint64_t pid = 0;
    TaskStatus status = RUNNING;
    uint32_t fd_cleanup_state = 0;
    lock_queue *file_open = nullptr;
    lock_queue *thread_queue = nullptr;
    LinuxPidIdentity *linux_pid_identity = nullptr;
    bool linux_abi = false;
    vfs_node_t procfs_node = nullptr;
    char name[32] = "process";
    char *cmdline = nullptr;
    char **argv = nullptr;
    size_t argc = 0;
    char *exe_path = nullptr;
    uint32_t uid = 1000, gid = 1000;
    bool notify_pcor_registered = false;
    uint64_t notify_pcor_func = 0;
    int notify_pcor_pipe_write_fd = -1;
};
static thread_local bool irq_enabled = true;
static std::atomic<bool> scheduling{true};
static bool scheduler_is_enabled() { return scheduling; }
static bool scheduler_task_referenced(tcb_t owner) { return owner->referenced.load(); }
static void scheduler_yield() { assert(!held_locks && scheduling); std::this_thread::yield(); }
static void poll_notify_readiness() { assert(!held_locks); }
// No signal delivery, blocking record locks or user-namespace maps in these scenarios.
static bool signals_pending_quick(tcb_t) { return false; }
static void scheduler_sleep_ns(uint64_t) { std::abort(); }
void linux_id_map_file_close(LinuxIdMapFile *) { std::abort(); }
static LinuxUserNamespace *linux_credential_user_namespace(const LinuxCredential *) { std::abort(); }
static bool linux_credential_retain(LinuxCredential *) { std::abort(); }
// Fork table construction is exercised by the separate FD harness.
static lock_queue *queue_init() { return nullptr; }
static uint64_t get_rflags() { return irq_enabled ? 1ULL << 9 : 0; }
static void test_irq_disable() { irq_enabled = false; }
static void test_irq_enable() { irq_enabled = true; }
static void *checked_calloc(size_t count, size_t size)
{
    assert(!size || count <= size_t(-1) / size);
    void *memory = checked_malloc(count * size);
    if (memory) std::memset(memory, 0, count * size);
    return memory;
}
static lock_queue processes;
static lock_queue *pcb_group_queue = &processes;
static int procfs_id = 2, proc_self_id = 3;
static tcb_t procfs_bootstrap_owner;
static uint64_t procfs_bootstrap_tid;
constexpr uintptr_t PROC_REGISTER_ID = 6;
vfs_node_t procfs_root;

#define malloc checked_malloc
#define calloc checked_calloc
#define free checked_free
#include "linux_pid_namespace.cpp"
#include "fd_api.inc"
#include "fd_production.inc"
#include "proc_api.inc"
#include "proc_context.inc"
#include "proc_copy.inc"

static std::atomic<bool> copy_entered, copy_continue;
static thread_local unsigned copy_action;
static thread_local bool pause_publication_allocation;
static std::atomic<unsigned> publication_ready;
static void procfs_test_allocation_hook()
{
    if (!pause_publication_allocation) return;
    assert(!held_locks);
    pause_publication_allocation = false;
    ++publication_ready;
    while (publication_ready < 2) std::this_thread::yield();
}
static size_t procfs_copy_content(void *address, size_t offset, size_t size, const char *content, size_t length)
{
    assert(!held_locks);
    if (copy_action == 1)
    {
        copy_entered = true;
        while (!copy_continue) std::this_thread::yield();
    }
    if (copy_action == 2)
    {
        copy_entered = true;
        syscall(SYS_exit, 0); // Selected callback cut, with no C++ unwinding.
        std::abort();
    }
    return procfs_copy_content_impl(address, offset, size, content, length);
}

// Formatting unrelated CPU/VMA metrics is outside this lifetime test. All
// actual process handles, guards, callbacks, FD lookup and retire/free run below.
const char filesystems_content[] = "ext4\n";
static char *metric(size_t *size)
{
    *size = 5;
    return checked_strdup("info\n");
}
static char *proc_gen_cpuinfo(size_t *size) { return metric(size); }
static char *proc_gen_meminfo(size_t *size) { return metric(size); }
static char *proc_gen_uptime(size_t *size) { return metric(size); }
static char *proc_gen_loadavg(size_t *size) { return metric(size); }
static char *proc_gen_root_stat(size_t *size) { return metric(size); }
static char *proc_gen_mounts(size_t *size) { return metric(size); }
static char *proc_gen_statm_file(pcb_t, size_t *size) { return metric(size); }
static char *proc_gen_maps_file(pcb_t, size_t *size) { return metric(size); }
static char *proc_gen_stat_file(pcb_t, size_t *size) { return metric(size); }
static char *proc_gen_status_file(pcb_t, const size_t *, size_t *size) { return metric(size); }
static size_t acpi_battery_format_status(char *buffer, size_t capacity)
{
    assert(!held_locks);
    return (size_t)snprintf(buffer, capacity, "version=1\nstate=ready\npresent=1\nvalid=1\ncapacity_percent=21\n");
}
static uint32_t proc_task_uid(pcb_t process) { return process->uid; }
static uint32_t proc_task_gid(pcb_t process) { return process->gid; }
#include "proc_callbacks.inc"
#include "proc_mount.inc"
#include "proc_tail.inc"
#undef malloc
#undef calloc
#undef free

static process kernel_process;
static task main_task, reaper_task;

static void initialize(bool create_mount = true)
{
    current = &main_task;
    main_task.parent_group = &kernel_process;
    reaper_task.parent_group = &kernel_process;
    std::strcpy(kernel_process.name, "current-must-not-leak");
    fixture();
    static vfs_callback callbacks, self_callbacks;
    callbacks = *fs_callbacks[1];
    callbacks.open = procfs_open;
    callbacks.close = procfs_close;
    callbacks.read = procfs_read;
    callbacks.write = procfs_write;
    callbacks.stat = procfs_stat;
    callbacks.readlink = procfs_readlink;
    self_callbacks = callbacks;
    self_callbacks.open = procfs_self_open;
    self_callbacks.close = procfs_self_close;
    self_callbacks.read = procfs_self_read;
    self_callbacks.write = procfs_self_write;
    self_callbacks.stat = procfs_self_stat;
    self_callbacks.readlink = procfs_self_readlink;
    fs_callbacks[2] = &callbacks;
    fs_callbacks[3] = &self_callbacks;
    fs_nextid = 4;
    vfs_set_name_lookup(procfs_id, procfs_lookup_name);
    vfs_set_caller_view(procfs_id, procfs_caller_view);
    vfs_set_unmount_quiescence(2, true);
    vfs_set_readonly(2, true);
    vfs_set_readonly(3, true);
    if (!create_mount) return;
    procfs_root = vfs_node_alloc(rootdir, "proc");
    assert(procfs_root);
    procfs_root->type = file_dir;
    procfs_root->mode = 0555;
    procfs_root->fsid = 2;
    procfs_root->root = procfs_root;
    procfs_root->is_mount = true;
    auto *self = vfs_node_alloc(procfs_root, "self");
    assert(self);
    self->fsid = 3;
    self->type = file_symlink;
    self->mode = 0777;
    procfs_self_open(nullptr, "self", self);
}

static pcb_t publish(uint64_t pid, const char *name)
{
    auto *process = new struct process;
    process->pid = pid;
    process->file_open = new lock_queue;
    std::snprintf(process->name, sizeof(process->name), "%s", name);
    auto *entry = static_cast<lock_node *>(checked_calloc(1, sizeof(lock_node)));
    entry->data = process;
    entry->index = pid;
    spin_lock(&processes.lock);
    entry->prev = processes.tail;
    if (entry->prev) entry->prev->next = entry;
    else processes.head = entry;
    processes.tail = entry;
    ++processes.size;
    spin_unlock(&processes.lock);
    return process;
}

static void withdraw(pcb_t process)
{
    lock_node *removed = nullptr;
    spin_lock(&processes.lock);
    for (lock_node *entry = processes.head; entry; entry = entry->next)
        if (entry->data == process)
        {
            if (entry->prev) entry->prev->next = entry->next;
            else processes.head = entry->next;
            if (entry->next) entry->next->prev = entry->prev;
            else processes.tail = entry->prev;
            --processes.size;
            removed = entry;
            break;
        }
    spin_unlock(&processes.lock);
    checked_free(removed);
    process->status = DEATH;
}

static void drain_descriptors(pcb_t process)
{
    lock_queue *table = fd_detach_process_table(process);
    if (!table) return;
    while (auto *handle = fd_detach_first(table)) assert(fd_retire_handle(handle) == 0);
    delete table;
}

static void collect(pcb_t process)
{
    withdraw(process);
    procfs_on_exit_task(process);
    drain_descriptors(process);
    delete process;
}

static vfs_node_t opened(uint64_t pid, const char *suffix)
{
    char path[96];
    std::snprintf(path, sizeof(path), "/proc/%llu/%s", (unsigned long long)pid, suffix);
    auto *node = vfs_open_metadata(path, false);
    assert(node && node->inode != 0);
    return node;
}

static std::string read_comm(vfs_node_t node)
{
    char bytes[96] = {};
    size_t count = vfs_read(node, bytes, 0, sizeof(bytes));
    assert(count != size_t(-1));
    return std::string(bytes, count);
}

static void assert_retired(vfs_node_t node)
{
    char bytes[96];
    assert(vfs_read(node, bytes, 0, sizeof(bytes)) == size_t(-1) && vfs_last_error() == ENOENT);
    assert(procfs_stat(node->handle, node) == -ENOENT);
}

static void finish()
{
    for (unsigned i = 0; i < 100 && retired_contexts; ++i) procfs_reap_retired();
    assert(!retired_contexts && !process_contexts && !process_operations && !processes.head);
    assert(procfs_root->refcount == 1);
    // End-of-test private teardown closes directory backend handles too. A
    // generic void directory-reference free intentionally does not do that.
    procfs_root->is_mount = false;
    assert(vfs_prune_child(rootdir, procfs_root) == 0);
    procfs_root = nullptr;
    cleanup();
    assert(!live_allocations);
}

static void retired()
{
    auto *target = publish(42, "target");
    auto *comm = opened(42, "comm");
    assert(read_comm(comm) == "target\n");
    auto *handle = static_cast<proc_handle_t *>(comm->handle);
    assert(!handle->task && handle->process);
    assert(vfs_uses_managed_lifetime(comm));
    auto *source = static_cast<fd_file_handle *>(checked_calloc(1, sizeof(fd_file_handle)));
    source->node = comm;
    source->flags = O_RDONLY;
    fd_file_handle *duplicate = fd_dup(source);
    assert(duplicate && duplicate->node == comm && comm->refcount == 3);
    assert(fd_retire_handle(duplicate) == 0);
    assert(comm->refcount == 2);
    assert(vfs_mkfile("/proc/42/forbidden") == -1 && vfs_last_error() == EROFS);
    assert(vfs_rename(comm, "/proc/42/renamed") == -1 && vfs_last_error() == EROFS);
    assert(vfs_delete(comm) == -1 && vfs_last_error() == EROFS);
    assert(handle->process->node == target->procfs_node && comm->refcount == 2);
    collect(target);
    assert(!vfs_open_metadata("/proc/42/comm", false));
    assert_retired(comm); // The PCB has already been deleted under ASan.
    assert(retired_contexts && procfs_root->refcount > 1);
    assert(fd_retire_handle(source) == 0);
    finish();
}

static void live()
{
    auto *target = publish(43, "live");
    auto *comm = opened(43, "comm");
    task reader;
    reader.parent_group = &kernel_process;
    copy_entered = copy_continue = false;
    std::thread reading([&] { current = &reader; copy_action = 1; assert(read_comm(comm) == "live\n"); });
    while (!copy_entered) std::this_thread::yield();
    std::atomic<bool> done{false};
    std::thread exiting([&] { current = &reaper_task; collect(target); done = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    assert(!done && process_operations && process_operations->process->active == 1);
    copy_continue = true;
    reading.join(); exiting.join();
    assert(done);
    assert_retired(comm);
    vfs_close(comm);
    finish();
}

static vfs_node_t descriptor(pcb_t process, int number, const char *name, uint16_t type = file_none)
{
    auto *node = child(rootdir, name, type);
    node->inode = uint64_t(number + 100);
    auto *handle = static_cast<fd_file_handle *>(checked_calloc(1, sizeof(fd_file_handle)));
    ++node->refcount;
    handle->node = node;
    handle->flags = O_RDONLY;
    assert(fd_install_handle(process, handle, number, true) == number);
    return node;
}

static std::string read_link(vfs_node_t node)
{
    char bytes[256] = {};
    size_t count = vfs_readlink(node, bytes, sizeof(bytes));
    assert(count != size_t(-1));
    return std::string(bytes, count);
}

static void dead()
{
    auto *target = publish(44, "dead");
    descriptor(target, 7, "socket-target", file_socket);
    auto *link = opened(44, "fd/7");
    auto *owner = new task;
    owner->parent_group = &kernel_process;
    owner->referenced = true;
    copy_entered = false;
    // Create the collector before the raw no-unwind thread exit. Reusing that
    // Linux thread's TLS allocation is unsupported by ASan's pthread shim.
    std::atomic<bool> done{false}, collect_now{false};
    std::thread exiting([&]
    {
        current = &reaper_task;
        while (!collect_now) std::this_thread::yield();
        collect(target);
        done = true;
    });
    std::thread reading([&] { current = owner; copy_action = 2; (void)read_link(link); std::abort(); });
    reading.join();
    owner->status = DEATH;
    assert(copy_entered && process_operations);
    drain_descriptors(target); // Logically close while its abandoned FD ticket lives.
    collect_now = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    assert(!done && process_operations);
    owner->referenced = false;
    exiting.join();
    assert(done && !process_operations);
    assert(procfs_operation_thread_exit(owner));
    delete owner;
    assert_retired(link);
    vfs_close(link);
    finish();
}

static void fd_refresh()
{
    auto *target = publish(45, "descriptors");
    auto *original = descriptor(target, 7, "original");
    auto *link = opened(45, "fd/7");
    assert(read_link(link) == "/original");
    task reader;
    reader.parent_group = &kernel_process;
    copy_entered = copy_continue = false;
    std::thread reading([&]
    {
        current = &reader;
        copy_action = 1;
        assert(read_link(link) == "/original");
    });
    while (!copy_entered) std::this_thread::yield();
    auto *replacement = descriptor(target, 7, "replacement");
    assert(original->refcount == 2); // Retired descriptor still held by the reader.
    target->uid = 1001;
    target->gid = 2001;
    auto *directory = opened(45, "fd");
    assert(directory->owner == 1001 && directory->group == 2001 &&
           link->owner == 1001 && link->group == 2001);
    copy_continue = true;
    reading.join();
    assert(original->refcount == 1);
    assert(read_link(link) == "/replacement");
    auto *same = opened(45, "fd/7");
    assert(same == link);
    vfs_close(same);
    auto *removed = fd_detach_descriptor(target, 7);
    assert(removed && fd_retire_handle(removed) == 0 && replacement->refcount == 1);
    procfs_open(nullptr, "fd", directory); // Busy proc link remains valid.
    assert(link->refcount == 2);
    char bytes[64];
    assert(vfs_readlink(link, bytes, sizeof(bytes)) == size_t(-1) && vfs_last_error() == EBADF);
    vfs_close(link);
    procfs_open(nullptr, "fd", directory);
    assert(!directory->child);
    vfs_close(directory);
    collect(target);
    finish();
}

static void self()
{
    auto *first = publish(46, "first");
    auto *second = publish(47, "second");
    int before = live_allocations;
    scheduling = false;
    spin_lock(&processes.lock);
    procfs_on_new_task(first);
    spin_unlock(&processes.lock);
    scheduling = true;
    assert(live_allocations == before && !first->procfs_node && !process_contexts);
    task first_task, second_task;
    first_task.parent_group = first; second_task.parent_group = second;
    for (unsigned i = 0; i < 20; ++i)
    {
        current = i % 2 ? &first_task : &second_task;
        auto *comm = vfs_open("/proc/self/comm");
        assert(comm && read_comm(comm) == (i % 2 ? "first\n" : "second\n"));
        vfs_close(comm);
    }
    current = &main_task;
    collect(first); collect(second);
    finish();
}

static void publication()
{
    auto *target = publish(48, "publication");
    for (int failure = 0; failure < 48; ++failure)
    {
        fail_allocation = failure;
        procfs_update_task_list();
        fail_allocation = -1;
        if (target->procfs_node) break;
    }
    task left, right;
    left.parent_group = right.parent_group = &kernel_process;
    auto *racing = publish(49, "racing");
    publication_ready = 0;
    auto competing = [&]()
    {
        ProcfsOperation operation;
        assert(operation.acquire(49));
        pause_publication_allocation = true;
        assert(procfs_ensure_process(operation));
        for (unsigned i = 0; i < 40; ++i) procfs_update_task_list();
    };
    std::thread a([&] { current = &left; competing(); });
    std::thread b([&] { current = &right; competing(); });
    a.join(); b.join();
    unsigned count = 0;
    for (list_t entry = procfs_root->child; entry; entry = entry->next)
    {
        auto *node = static_cast<vfs_node_t>(entry->data);
        if (node->name && !strcmp(node->name, "48")) ++count;
    }
    assert(count == 1 && target->procfs_node);
    auto *comm = opened(48, "comm");
    assert(read_comm(comm) == "publication\n");
    vfs_close(comm);
    collect(target); collect(racing);

    auto *cancelled = publish(50, "cancelled-before-publish");
    publication_ready = 0;
    std::thread creator([&]
    {
        current = &left;
        ProcfsOperation operation;
        assert(operation.acquire(50));
        pause_publication_allocation = true;
        assert(!procfs_ensure_process(operation));
    });
    while (publication_ready != 1) std::this_thread::yield();
    std::atomic<bool> exited{false};
    std::thread collector([&] { current = &reaper_task; collect(cancelled); exited = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    assert(!exited);
    publication_ready = 2;
    creator.join(); collector.join();
    assert(exited && !vfs_open_metadata("/proc/50/comm", false));
    finish();
}

static unsigned foreign_closes;
static bool foreign_error;
static void *foreign_pointer;
static int close_foreign(void *handle, vfs_node_t node)
{
    assert(!held_locks && node->fsid == 4 && handle == foreign_pointer);
    ++foreign_closes;
    return foreign_error ? -EIO : 0;
}

static void mounting()
{
    static vfs_callback old_callbacks = *fs_callbacks[1];
    fs_callbacks[4] = &old_callbacks;
    fs_nextid = 5;
    vfs_set_finalize_node(4, close_foreign);
    uint64_t foreign_storage[2] = {0x1234, 0x5678};
    foreign_pointer = foreign_storage; // Deliberately too short for proc_handle.
    auto make_target = [&]()
    {
        vfs_node_t target = vfs_node_alloc(rootdir, "proc");
        assert(target);
        target->type = file_dir;
        target->fsid = 4;
        target->handle = foreign_pointer;
        ++target->refcount; // Bootstrap caller's open mountpoint reference.
        return target;
    };
    vfs_node_t target = make_target();
    int allocated = live_allocations;
    assert(procfs_mount(reinterpret_cast<const char *>(PROC_REGISTER_ID), target) == -EOPNOTSUPP);
    assert(live_allocations == allocated && !foreign_closes && !procfs_root);
    scheduling = false;
    procfs_bootstrap_owner = &main_task;
    procfs_bootstrap_tid = main_task.tid;
    current = &reaper_task;
    assert(procfs_mount(reinterpret_cast<const char *>(PROC_REGISTER_ID), target) == -EOPNOTSUPP);
    current = &main_task;
    ++main_task.tid;
    assert(procfs_mount(reinterpret_cast<const char *>(PROC_REGISTER_ID), target) == -EOPNOTSUPP);
    --main_task.tid;
    foreign_error = true;
    assert(procfs_mount(reinterpret_cast<const char *>(PROC_REGISTER_ID), target) == -EIO);
    assert(foreign_closes == 1 && target->fsid == 4 && !target->child && !procfs_root);
    assert(live_allocations == allocated);
    vfs_close(target);
    assert(vfs_prune_child(rootdir, target) == 0);
    target = make_target();
    foreign_error = false;
    for (int failure = 0; failure < 12; ++failure)
    {
        allocated = live_allocations;
        fail_allocation = failure;
        assert(procfs_mount(reinterpret_cast<const char *>(PROC_REGISTER_ID), target) == -ENOMEM);
        fail_allocation = -1;
        assert(live_allocations == allocated && !procfs_root && foreign_closes == 1 && target->fsid == 4);
    }
    assert(procfs_mount(reinterpret_cast<const char *>(PROC_REGISTER_ID), target) == 0);
    assert(foreign_closes == 2 && procfs_root == target && target->fsid == 2 && target->is_mount);
    auto *handle = static_cast<proc_handle_t *>(target->handle);
    assert(handle && !strcmp(handle->name, "proc_root") && !handle->task && !handle->process);
    assert(procfs_mount(reinterpret_cast<const char *>(PROC_REGISTER_ID), target) == -EBUSY);
    procfs_bootstrap_owner = nullptr;
    procfs_bootstrap_tid = 0;
    scheduling = true;
    vfs_close(target);
    auto *power = vfs_open_metadata("/proc/power_supply", false);
    assert(power && power->mode == 0444);
    char expected_power[256], actual_power[256]{};
    size_t power_size = acpi_battery_format_status(expected_power, sizeof(expected_power));
    assert(procfs_stat(power->handle, power) == 0 && power->size == power_size);
    for (size_t offset = 0; offset < power_size;)
    {
        size_t copied = procfs_read(power->handle, actual_power + offset, offset, 3);
        assert(copied > 0 && copied <= 3);
        offset += copied;
    }
    assert(!strcmp(actual_power, expected_power));
    assert(procfs_read(power->handle, actual_power, power_size, 1) == 0);
    assert(procfs_write(power->handle, actual_power, 0, 1) == size_t(-1) && permissions_file_error() == EROFS);
    vfs_close(power);
    auto *process = publish(51, "mounted");
    auto *comm = opened(51, "comm");
    assert(read_comm(comm) == "mounted\n");
    vfs_close(comm);
    collect(process);
    finish();
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const std::string mode = argv[1];
    initialize(mode != "mount");
    if (mode == "retired") retired();
    else if (mode == "live") live();
    else if (mode == "dead") dead();
    else if (mode == "fd") fd_refresh();
    else if (mode == "self") self();
    else if (mode == "publication") publication();
    else if (mode == "mount") mounting();
    else std::abort();
    std::printf("PASS actual procfs %s\n", mode.c_str());
    return 0;
}
