// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <mutex>
#include <net/if.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <thread>
#include <type_traits>
#include "../OpenXJ380/include/linux_termios2.h"

using socket_ifreq_t = struct ifreq;

// The kernel ioctl ABI takes an int request; host _IOR macros use unsigned.
constexpr int kHostGetPtn = static_cast<int>(TIOCGPTN);
constexpr int kHostGetPtLock = static_cast<int>(TIOCGPTLCK);
#undef TIOCGPTN
#undef TIOCGPTLCK
#define TIOCGPTN kHostGetPtn
#define TIOCGPTLCK kHostGetPtLock

constexpr int EOK = 0;
struct spin_t { std::mutex value; };
static thread_local unsigned locked;
static void spin_lock(spin_t *lock) { lock->value.lock(); ++locked; }
static void spin_unlock(spin_t *lock) { assert(locked); --locked; lock->value.unlock(); }
struct pipe_info_t { uint32_t ptr = 0; spin_t lock; int read_fds = 1, write_fds = 1; } test_pipe;
struct pipe_specific_t { bool write; pipe_info_t *info; } reader{false, &test_pipe}, writer{true, &test_pipe};
struct Node { unsigned type; uint64_t flags; void *handle; } node{256, 0, &reader};
struct fd_file_handle { Node *node; uint64_t flags; } descriptor{&node, 0};
struct Process { bool linux_abi = true; } process;
using pcb_t = Process *;
struct Task { pcb_t parent_group; } task{&process};
static Task *get_current_task() { return &task; }
static int pins, allocations, user_value = -1, copies;
static bool bad_copy, fail_allocation;
struct FdOperation {
    bool held = false;
    int acquire(int fd) { if (fd != 7) return -EBADF; held = true; ++pins; return 0; }
    fd_file_handle *get() { assert(held); return &descriptor; }
    int set_status_flags(uint64_t, uint64_t) { return 0; }
    ~FdOperation() { if (held) --pins; }
};
constexpr unsigned file_socket = 16;
static void *linux_process_scope(pcb_t) { return nullptr; }
static int socket_check_scope(Node *value) { assert(value == &node && pins == 1); return 0; }
static bool gfx_render_is_file(Node *) { return false; }
static int gfx_render_ioctl(Node *, uint32_t, void *) { assert(false); return -ENOTTY; }
static int socket_apply_flags(Node *, uint64_t) { return -ENOSYS; }
static bool trace_xbps_task() { return false; }
static void write_serial_fmt(const char *, ...) {}
static void *current_user_pagedir() { assert(!locked); return &process; }
static bool copy_from_user_pagedir(void *, void *, const void *, size_t) { assert(false); return false; }
static bool copy_to_user_pagedir(void *, void *to, const void *from, size_t size)
{
    assert(!locked && pins == 1 && size == sizeof(int));
    ++copies;
    if (bad_copy || to != &user_value) return false;
    memcpy(to, from, size);
    return true;
}
static void *checked_calloc(size_t count, size_t size)
{
    assert(!locked && pins == 1);
    if (fail_allocation) return nullptr;
    void *value = calloc(count, size); if (value) ++allocations; return value;
}
static void checked_free(void *value) { assert(!locked); if (value) --allocations; free(value); }
#include "pipe_ioctl.inc"
using errno_t = int;
#include "ioctl_type.inc"
static_assert(std::is_same<decltype(&pipefs_ioctl), vfs_ioctl_t>::value, "pipe ioctl callback ABI");
static int vfs_ioctl(Node *value, int command, void *argument)
{
    assert(!locked && pins == 1 && value == &node);
    assert(argument != &user_value); // Never pass a user pointer to a VFS callback.
    return pipefs_ioctl(value->handle, command, argument);
}
#define unlikely(value) (value)
#define SYSCALL_FAULT_(value) (uint64_t(-(value)))
#define sys_(name, ...) uint64_t sys_##name(__VA_ARGS__)
#define calloc checked_calloc
#define free checked_free
#include "ioctl_helpers.inc"
#include "ioctl.inc"
#undef calloc
#undef free

int main()
{
    static_assert(FIONREAD == 0x541B, "Linux FIONREAD ABI");
    test_pipe.ptr = 17;
    assert(sys_ioctl(7, FIONREAD, &user_value) == 0 && user_value == 17 && test_pipe.ptr == 17 && copies == 1);
    node.handle = &writer;
    assert(sys_ioctl(7, FIONREAD, &user_value) == 0 && user_value == 17);
    test_pipe.write_fds = 0;
    assert(sys_ioctl(7, FIONREAD, &user_value) == 0 && user_value == 17);
    test_pipe.ptr = 0;
    assert(sys_ioctl(7, FIONREAD, &user_value) == 0 && user_value == 0);
    assert(int64_t(sys_ioctl(8, FIONREAD, &user_value)) == -EBADF);
    assert(int64_t(sys_ioctl(7, FIONREAD, nullptr)) == -EFAULT);
    assert(int64_t(sys_ioctl(7, FIONREAD, reinterpret_cast<void *>(1))) == -EFAULT);
    fail_allocation = true;
    assert(int64_t(sys_ioctl(7, FIONREAD, &user_value)) == -ENOMEM);
    fail_allocation = false;
    bad_copy = true;
    assert(int64_t(sys_ioctl(7, FIONREAD, &user_value)) == -EFAULT);
    bad_copy = false;
    assert(pipefs_ioctl(nullptr, FIONREAD, &user_value) == -EBADF);
    assert(pipefs_ioctl(&reader, FIONREAD, nullptr) == -EFAULT);
    assert(int64_t(sys_ioctl(7, 0x7fffffff, nullptr)) == -ENOSYS);
    auto query = [] {
        for (int index = 0; index < 5000; ++index) {
            int available = -1;
            assert(!pipefs_ioctl(&reader, FIONREAD, &available));
            assert(available == 0 || available == 8192);
        }
    };
    std::thread writes([] {
        for (int index = 0; index < 5000; ++index) {
            spin_lock(&test_pipe.lock); test_pipe.ptr = index % 2 ? 0 : 8192; spin_unlock(&test_pipe.lock);
        }
    }), first(query), second(query);
    writes.join(); first.join(); second.join();
    assert(!pins && !allocations && !locked);
    puts("Pipe FIONREAD: direction, EOF, nonconsumption, faults, OOM and concurrent snapshots passed");
}
