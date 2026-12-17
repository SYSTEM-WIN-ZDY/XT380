#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cerrno>
#include <initializer_list>
#include <syscall/file_io_scope.h>

bool no_interrupt;
static bool irq, ready = true, fs_initialized, fail_copy, early_return;
static unsigned depth, enables, disables, pins, calls, socket_heartbeats;
static int operation_error, path_error, io_error;
static bool expected_irq, entry_irq_for_tail;

bool are_interrupts_enabled() { return irq; }
void enable_intr() { assert(fs_initialized); irq = true; ++enables; }
void disable_intr() { irq = false; ++disables; }
bool scheduler_is_enabled() { return ready && depth == 0; }

constexpr unsigned TASK_APPLICATION_LEVEL = 2;
constexpr uint64_t SELECTOR_USER_CS = 35, SELECTOR_USER_DS = 27;
struct Process { bool linux_abi; void *file_open; } process;
struct Task { unsigned task_level; uint64_t fs_base; Process *parent_group; } task{2, 0, &process};
using tcb_t = Task *;
using pcb_t = Process *;
tcb_t get_current_task() { return &task; }
uint64_t read_fsbase() { fs_initialized = true; return 0x12340000; }
void write_fsbase(uint64_t value) { task.fs_base = value; fs_initialized = true; }
struct X64_REGS { uint64_t rax, rdi, rsi, rdx, r10, r8, r9, rcx, r11, rip, cs, rflags, rsp, ss; };
struct stat { uint64_t size; };
static char bytes[] = "PCM-data";
struct DirectoryNode;
struct ListNode { DirectoryNode *data; ListNode *next; };
struct DirectoryNode {
    unsigned type;
    uint64_t inode;
    const char *name;
    ListNode *child;
    uint64_t flags = 0;
};
using vfs_node_t = DirectoryNode *;
constexpr unsigned file_dir = 1, IME_FILE_LIST = 1;
struct fd_file_handle { uint64_t offset; vfs_node_t node; uint64_t flags; } handle;
struct dirent { long d_ino, d_off; unsigned short d_reclen; unsigned char d_type; char d_name[256]; };
struct page_directory_t {} directory;
static bool child_locked, saved_child_irq, mapped = true, directory_access = true, append_during_prefault;
static int failed_directory_copy = -1, directory_copies;
static DirectoryNode children[] = {{0, 11, "one", nullptr}, {0, 12, "two", nullptr},
                                    {0, 13, "three", nullptr}, {0, 14, "four", nullptr}};
static ListNode child_links[] = {{&children[0], &child_links[1]}, {&children[1], &child_links[2]},
                                 {&children[2], nullptr}, {&children[3], nullptr}};
static DirectoryNode root_directory{file_dir, 1, "/", child_links};
static page_directory_t *current_user_pagedir() { assert(irq == expected_irq && !child_locked); return &directory; }
static bool user_range_mapped(page_directory_t *value, void *, size_t)
{
    assert(value == &directory && irq == expected_irq && !child_locked);
    if (append_during_prefault) child_links[2].next = &child_links[3];
    return mapped;
}
static bool vfs_check_access(vfs_node_t node, void *, unsigned operation)
{
    assert(irq == expected_irq && !child_locked && pins == 1 && node == &root_directory && operation == IME_FILE_LIST);
    return directory_access;
}
static int vfs_last_error() { return EACCES; }
static void vfs_child_lock() { assert(!child_locked); child_locked = true; saved_child_irq = irq; irq = false; }
static void vfs_child_unlock() { assert(child_locked); child_locked = false; irq = saved_child_irq; }
static size_t list_length(ListNode *node)
{
    assert(child_locked && !irq); size_t count = 0; for (; node; node = node->next) ++count; return count;
}
static ListNode *checked_link(ListNode *node) { assert(child_locked && !irq); return node; }
#define list_foreach(head, entry) for (ListNode *entry = checked_link(head); entry; entry = checked_link(entry->next))
static unsigned char dirent_type_from_node(vfs_node_t node) { assert(child_locked && node); return 8; }
static bool copy_to_user_pagedir(page_directory_t *value, void *to, const void *from, size_t length)
{
    assert(value == &directory && child_locked && !irq && length == sizeof(dirent));
    ++directory_copies;
    if (directory_copies == failed_directory_copy) return false;
    memcpy(to, from, length); return true;
}
class FdOperation
{
    bool pinned = false;
public:
    int acquire(int fd)
    {
        assert(irq == expected_irq && fd == 7);
        if (operation_error) return operation_error;
        pinned = true; ++pins; return 0;
    }
    fd_file_handle *get() { assert(pinned); return &handle; }
    ~FdOperation() { if (pinned) { assert(pins == 1); --pins; } }
};
class FdPositionScope
{
    bool acquired = false;
public:
    int acquire(FdOperation &)
    {
        assert(irq == expected_irq && !child_locked && pins == 1);
        acquired = true;
        return 0;
    }
    ~FdPositionScope() { if (acquired) assert(irq == expected_irq && !child_locked && pins == 1); }
};
#define unlikely(value) (value)
#define SYSCALL_FAULT_(error) ((uint64_t)-(error))
constexpr size_t USER_PATH_MAX = 4096;

static uint64_t read_from_handle(fd_file_handle *value, uint8_t *out, size_t size)
{
    assert(irq == expected_irq && pins == 1 && value == &handle && size == 8);
    ++calls;
    if (io_error) return (uint64_t)-io_error;
    memcpy(out, bytes, size); value->offset += size; return size;
}
static int resolve_user_path_at(int fd, char *name, char **out)
{
    assert(irq == expected_irq && fd == -100 && name);
    if (path_error) return path_error;
    *out = strdup(name); assert(*out); return 0;
}
static uint64_t open_kernel_path(char *path, uint64_t flags, uint64_t mode)
{
    assert(irq == expected_irq && strcmp(path, "/users/test/settings.json") == 0);
    assert(flags == 3 && mode == 0644); ++calls;
    return io_error ? (uint64_t)-io_error : 7;
}
static int copy_string_from_user(char **out, char *value, size_t limit)
{
    assert(irq == expected_irq && limit == USER_PATH_MAX);
    if (fail_copy) return -EFAULT;
    *out = strdup(value); assert(*out); return 0;
}
static char *vfs_cwd_path_build(char *path) { assert(irq == expected_irq); return strdup(path); }
static uint64_t stat_kernel_path(char *path, struct stat *out)
{
    assert(irq == expected_irq && strcmp(path, "/users/test/settings.json") == 0);
    ++calls; out->size = 123; return io_error ? (uint64_t)-io_error : 0;
}
static uint64_t copy_stat_to_user(struct stat *out, struct stat *value)
{
    assert(irq == expected_irq); *out = *value; return 0;
}
static uint64_t do_xapi_OpenFile(uint64_t path) { assert(irq == expected_irq && path); ++calls; return 91; }
static uint64_t do_xapi_RequestFileAccess(uint64_t path, uint64_t access, uint64_t offered)
{
    assert(irq == expected_irq && path && access == 3 && offered == 0644); ++calls; return (uint64_t)-EACCES;
}

constexpr int SOCK_TYPE_MASK = 15, SOCK_CLOEXEC = 02000000, SOCK_NONBLOCK = 04000;
constexpr uint64_t O_CLOEXEC = SOCK_CLOEXEC, O_NONBLOCK = SOCK_NONBLOCK, file_socket = 2;
static int socket_result = 7, socket_flags_error;

static int socket_open(int domain, int type, int protocol)
{
    assert(domain == 2 && type == 1 && protocol == 0 && irq == expected_irq);
    // Model a provider readiness wait. A pending timer must be deliverable
    // throughout the call, even when creation eventually returns ENETDOWN.
    for (unsigned retry = 0; retry < 1000; ++retry)
        if (irq) ++socket_heartbeats;
    ++calls;
    return socket_result;
}

static void *queue_get(void *queue, int fd)
{
    assert(queue == process.file_open && fd == 7 && irq == expected_irq);
    return &handle;
}

static int socket_apply_flags(vfs_node_t node, uint64_t flags)
{
    assert(node == &root_directory && irq == expected_irq &&
           flags == (O_CLOEXEC | O_NONBLOCK));
    return socket_flags_error;
}

// Exit deferral is exercised with real mutexes in test_kernel_operation_exit.py.
struct KernelBoundaryScope { ~KernelBoundaryScope() {} void finish() {} };
#include "file_io_handlers.inc"
#include "file_io_dispatch.inc"

static void reset(bool entry_irq = false)
{
    entry_irq_for_tail = entry_irq;
    irq = entry_irq;
    ready = true;
    no_interrupt = false;
    depth = 0;
    fs_initialized = false;
    enables = disables = pins = calls = 0; operation_error = path_error = io_error = 0;
    fail_copy = early_return = false; expected_irq = true;
    child_locked = false; mapped = directory_access = true; append_during_prefault = false;
    failed_directory_copy = -1; directory_copies = 0; child_links[2].next = nullptr;
    handle.offset = 0; handle.node = &root_directory; handle.flags = root_directory.flags = 0;
    root_directory.type = file_dir; socket_result = 7; socket_flags_error = 0; socket_heartbeats = 0;
}
static void guard_matrix()
{
    for (bool entry : {false, true})
    {
        for (unsigned gate = 0; gate < 4; ++gate)
        {
            for (uint64_t number : {uint64_t(SYS_OPENAT), uint64_t(SYS_SOCKET)})
            {
                reset(entry); fs_initialized = true;
                if (gate == 1) ready = false;
                if (gate == 2) depth = 2;
                if (gate == 3) no_interrupt = true;
                { FileIoSyscallScope scope(number); assert(irq == (entry || gate == 0)); }
                assert(irq == (entry && !no_interrupt)); assert(depth == (gate == 2 ? 2U : 0U));
            }
        }
    }
    reset(); fs_initialized = true;
    { FileIoSyscallScope outer(SYS_STAT); assert(irq);
      { FileIoSyscallScope nested(SYS_READ); assert(irq); } assert(irq);
      outer.finish(); assert(!irq); unsigned before = disables; outer.finish(); assert(disables == before); }
    assert(!irq && enables == 3 && disables == 1);
    reset(); fs_initialized = true;
    { FileIoSyscallScope unrelated(SYS_EXECVE); irq = true; }
    assert(irq && !enables && !disables); // A non-file scope does not restore another dispatch's changes.
    reset(true); fs_initialized = true;
    { FileIoSyscallScope file(SYS_READ); no_interrupt = true; } assert(!irq);
}

int main()
{
    guard_matrix();
    for (auto dispatch : {dispatch_root, dispatch_provider})
    {
        for (bool entry : {false, true})
        {
            for (int result : {7, -ENETDOWN, -EAFNOSUPPORT})
            {
                reset(entry);
                socket_result = result;
                X64_REGS socket_regs{};
                socket_regs.rax = SYS_SOCKET; socket_regs.rdi = 2; socket_regs.rsi = 1;
                dispatch(&socket_regs, 0x5000);
                assert((int64_t)socket_regs.rax == result && calls == 1 &&
                       socket_heartbeats == 1000 && irq == entry);
            }
            reset(entry); root_directory.type = file_socket;
            X64_REGS socket_regs{}; socket_regs.rax = SYS_SOCKET; socket_regs.rdi = 2;
            socket_regs.rsi = 1 | SOCK_CLOEXEC | SOCK_NONBLOCK;
            dispatch(&socket_regs, 0x5000);
            assert(socket_regs.rax == 7 && handle.flags == (O_CLOEXEC | O_NONBLOCK) && irq == entry);
            reset(entry); root_directory.type = file_socket; socket_flags_error = -EIO;
            socket_regs.rax = SYS_SOCKET;
            dispatch(&socket_regs, 0x5000);
            assert((int64_t)socket_regs.rax == -EIO && irq == entry);
            reset(entry);
            char path[] = "/users/test/settings.json";
            X64_REGS regs{}; regs.rax = SYS_OPENAT; regs.rdi = (uint64_t)-100;
            regs.rsi = (uint64_t)path; regs.rdx = 3; regs.r10 = 0644; regs.rcx = 0x4000; regs.r11 = 0x246;
            dispatch(&regs, 0x5000);
            assert(regs.rax == 7 && calls == 1 && irq == entry && fs_initialized);
            assert(regs.rip == 0x4000 && regs.rsp == 0x5000 && regs.cs == SELECTOR_USER_CS &&
                   regs.ss == SELECTOR_USER_DS);
            assert(task.fs_base == 0x12340000);
            reset(entry); path_error = -EACCES; regs.rax = SYS_OPENAT;
            dispatch(&regs, 0x5000); assert((int64_t)regs.rax == -EACCES && !calls && irq == entry);
            reset(entry); io_error = EIO; regs.rax = SYS_OPENAT;
            dispatch(&regs, 0x5000); assert((int64_t)regs.rax == -EIO && calls == 1 && irq == entry);
            reset(entry); char output[8] = {}; regs.rax = SYS_READ; regs.rdi = 7;
            regs.rsi = (uint64_t)output; regs.rdx = sizeof(output);
            dispatch(&regs, 0x5000); assert(regs.rax == 8 && !pins && !memcmp(output, bytes, 8) && irq == entry);
            reset(entry); operation_error = -EBADF; regs.rax = SYS_READ;
            dispatch(&regs, 0x5000); assert((int64_t)regs.rax == -EBADF && !pins && !calls && irq == entry);
            reset(entry); io_error = EIO; regs.rax = SYS_READ;
            dispatch(&regs, 0x5000); assert((int64_t)regs.rax == -EIO && !pins && calls == 1 && irq == entry);
            reset(entry);
            struct stat metadata{};
            regs.rax = SYS_STAT;
            regs.rdi = (uint64_t)path;
            regs.rsi = (uint64_t)&metadata;
            dispatch(&regs, 0x5000); assert(regs.rax == 0 && metadata.size == 123 && irq == entry);
            reset(entry); fail_copy = true; regs.rax = SYS_STAT;
            dispatch(&regs, 0x5000); assert((int64_t)regs.rax == -EFAULT && !calls && irq == entry);
            reset(entry); regs.rax = XAPI_OPEN_FILE; regs.rdi = (uint64_t)path;
            dispatch(&regs, 0x5000); assert(regs.rax == 91 && calls == 1 && irq == entry);
            reset(entry); regs.rax = XAPI_REQUEST_FILE_ACCESS; regs.rdi = (uint64_t)path; regs.rsi = 3; regs.rdx = 0644;
            dispatch(&regs, 0x5000); assert((int64_t)regs.rax == -EACCES && calls == 1 && irq == entry);
            reset(entry); dirent entries[4]{}; regs.rax = SYS_GETDENTS; regs.rdi = 7;
            regs.rsi = (uint64_t)entries; regs.rdx = 2 * sizeof(dirent);
            dispatch(&regs, 0x5000);
            assert(regs.rax == 2 * sizeof(dirent) && handle.offset == 2 * sizeof(dirent) && !pins &&
                   !child_locked && irq == entry);
            assert(entries[0].d_ino == 11 && entries[1].d_ino == 12 && !strcmp(entries[1].d_name, "two"));
            regs.rax = SYS_GETDENTS; regs.rdx = sizeof(entries); dispatch(&regs, 0x5000);
            assert(regs.rax == sizeof(dirent) && entries[0].d_ino == 13 && !pins && !child_locked && irq == entry);
            regs.rax = SYS_GETDENTS;
            dispatch(&regs, 0x5000);
            assert(!regs.rax && !pins && !child_locked && irq == entry);
            reset(entry); failed_directory_copy = 1; regs.rax = SYS_GETDENTS;
            dispatch(&regs, 0x5000);
            assert((int64_t)regs.rax == -EFAULT && !handle.offset && !pins && !child_locked && irq == entry);
            reset(entry); failed_directory_copy = 2; regs.rax = SYS_GETDENTS;
            dispatch(&regs, 0x5000);
            assert(regs.rax == sizeof(dirent) && handle.offset == sizeof(dirent) &&
                   !pins && !child_locked && irq == entry);
            reset(entry); mapped = false; regs.rax = SYS_GETDENTS;
            dispatch(&regs, 0x5000); assert((int64_t)regs.rax == -EFAULT && !pins && !child_locked && irq == entry);
            reset(entry); directory_access = false; regs.rax = SYS_GETDENTS;
            dispatch(&regs, 0x5000); assert((int64_t)regs.rax == -EACCES && !pins && !child_locked && irq == entry);
            reset(entry); append_during_prefault = true; regs.rax = SYS_GETDENTS;
            dispatch(&regs, 0x5000);
            assert(regs.rax == sizeof(entries) && entries[3].d_ino == 14 && !pins && !child_locked && irq == entry);
            reset(entry); early_return = true; regs.rax = SYS_OPENAT;
            assert((int64_t)dispatch(&regs, 0x5000) == -ECANCELED && irq == entry); // RAII error exit before finish.
        }
        for (unsigned gate = 0; gate < 3; ++gate)
        {
            reset(); expected_irq = false;
            if (gate == 0) ready = false;
            if (gate == 1) depth = 2;
            if (gate == 2) no_interrupt = true;
            char output[8] = {};
            X64_REGS regs{};
            regs.rax = SYS_READ;
            regs.rdi = 7;
            regs.rsi = (uint64_t)output;
            regs.rdx = 8;
            dispatch(&regs, 1); assert(regs.rax == 8 && !irq && !enables && !pins);
        }
    }
    puts("File syscall scope: both real dispatch entries and socket/openat/read/stat/getdents bodies, "
         "protected directory count/enumeration, native access/errors, IRQ gates and return-tail restore PASS");
}
