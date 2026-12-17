// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
constexpr unsigned file_socket = 0x200, file_delete = 0x4000;
struct Node { unsigned type, fsid; void *handle; uint64_t size, flags; char *name; };
using vfs_node_t = Node *;
struct fd_file_handle { Node *node; uint64_t flags; };
struct Provider { int (*accept)(void *, void **, sockaddr *, socklen_t *);
                  int (*set_flags)(void *, uint64_t); int (*close)(void *); };
using socket_provider_t = Provider;
using socket_setsockopt_fn = int (*)(void *, int, int, const void *, socklen_t);
struct socketfs_handle_t { Provider provider; void *socket; socket_setsockopt_fn setsockopt = nullptr; };
int socketfs_id = 17, live_pins = 0, accepted_calls = 0, close_calls = 0, applied_calls = 0;
bool fail_install = false, fail_flags = false;
uint64_t applied_flags;
struct Process { int pid = 77; } process;
struct Task { Process *parent_group = &process; int tid = 88; } task;
using tcb_t = Task *;
Task *get_current_task() { return &task; }
void *linux_process_scope(Process *) { return nullptr; }
int linux_thread_tid(Task *thread, void *) { return thread->tid; }
int linux_process_pid(Process *owner, void *) { return owner->pid; }
void *current_user_pagedir() { return nullptr; }
bool copy_from_user_pagedir(void *, void *out, const void *in, size_t size)
{ if (uintptr_t(in) < 4096) return false; memcpy(out, in, size); return true; }
bool copy_to_user_pagedir(void *, void *out, const void *in, size_t size)
{ if (uintptr_t(out) < 4096) return false; memcpy(out, in, size); return true; }
int provider_accept(void *, void **out, sockaddr *address, socklen_t *length)
{
    assert(live_pins);
    ++accepted_calls;
    *out = reinterpret_cast<void *>(0x5678);
    if (address)
    {
        memset(address, 0x5a, sizeof(sockaddr_in6));
        *length = sizeof(sockaddr_in6);
    }
    return 0;
}
int provider_flags(void *, uint64_t flags)
{ ++applied_calls; applied_flags = flags; return fail_flags ? -EIO : 0; }
int provider_close(void *) { ++close_calls; return 0; }
socketfs_handle_t listener_object{{provider_accept, provider_flags, provider_close}, reinterpret_cast<void *>(0x1234)};
bool socketfs_accessible(const socketfs_handle_t *handle) { return live_pins && handle == &listener_object; }
Node listener{file_socket, 17, &listener_object, UINT64_MAX, O_NONBLOCK, nullptr};
fd_file_handle listener_handle{&listener, O_NONBLOCK};
std::vector<fd_file_handle *> descriptors;
struct FdOperation
{
    fd_file_handle *handle = nullptr;
    int acquire(int fd)
    {
        handle = fd == 0 ? &listener_handle : fd > 0 && size_t(fd) <= descriptors.size() ? descriptors[fd - 1] : nullptr;
        if (!handle) return -EBADF;
        ++live_pins; return 0;
    }
    fd_file_handle *get() { return handle; }
    ~FdOperation() { if (handle) --live_pins; }
};
socketfs_handle_t *socketfs_get_handle(Node *node) { return static_cast<socketfs_handle_t *>(node->handle); }
Node *vfs_node_alloc(Node *parent, const char *name)
{ assert(!parent); auto *node = static_cast<Node *>(calloc(1, sizeof(Node))); node->name = strdup(name); return node; }
int fd_install_handle(Process *, fd_file_handle *handle, int, bool)
{
    assert(live_pins && applied_calls && handle->flags == applied_flags && handle->node->flags == applied_flags);
    assert(handle->node->type == (file_socket | file_delete));
    if (fail_install) return -EMFILE;
    descriptors.push_back(handle); return int(descriptors.size());
}
int fd_retire_handle(fd_file_handle *handle)
{
    auto *object = socketfs_get_handle(handle->node);
    object->provider.close(object->socket);
    free(object); free(handle->node->name); free(handle->node); free(handle);
    return 0;
}
fd_file_handle *fd_detach_descriptor_if(Process *, size_t fd, fd_file_handle *expected)
{
    if (!fd || fd > descriptors.size() || descriptors[fd - 1] != expected) return nullptr;
    descriptors[fd - 1] = nullptr; return expected;
}
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define sys_(name, ...) uint64_t sys_##name(__VA_ARGS__)
#include "accept4.inc"

int main()
{
    assert(sys_accept4(0, nullptr, nullptr, 1) == uint64_t(-EINVAL) && accepted_calls == 0);
    assert(sys_accept4(0, nullptr, reinterpret_cast<socklen_t *>(1), 0) == uint64_t(-EFAULT));
    assert(sys_accept4(5, nullptr, nullptr, 0) == uint64_t(-EBADF));
    int fd = int(sys_accept4(0, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
    assert(fd == 1 && (applied_flags & (O_NONBLOCK | O_CLOEXEC)) == (O_NONBLOCK | O_CLOEXEC));
    unsigned char truncated[32]; memset(truncated, 0xcc, sizeof(truncated));
    socklen_t length = 2;
    assert(sys_accept4(0, reinterpret_cast<sockaddr *>(truncated), &length, 0) == 2);
    assert(length == sizeof(sockaddr_in6) && truncated[0] == 0x5a && truncated[1] == 0x5a && truncated[2] == 0xcc);
    assert(applied_flags == O_RDWR); // accept4(flags=0) does not inherit listener NONBLOCK.
    int before = close_calls;
    length = sizeof(sockaddr_in6);
    assert(sys_accept4(0, reinterpret_cast<sockaddr *>(1), &length, 0) == uint64_t(-EFAULT));
    assert(close_calls == before + 1);
    fail_install = true;
    assert(sys_accept4(0, nullptr, nullptr, 0) == uint64_t(-EMFILE));
    assert(close_calls == before + 2);
    fail_install = false; fail_flags = true;
    assert(sys_accept4(0, nullptr, nullptr, 0) == uint64_t(-EIO));
    assert(close_calls == before + 3);
    int priority = -1;
    assert(!sys_sched_getparam(88, &priority) && priority == 0);
    assert(!sys_sched_getscheduler(77));
    assert(sys_sched_getparam(88, reinterpret_cast<int *>(1)) == uint64_t(-EFAULT));
    assert(sys_sched_getscheduler(999) == uint64_t(-ESRCH));
    assert(sys_sched_getscheduler(-1) == uint64_t(-EINVAL));
    for (auto *handle : descriptors) if (handle) fd_retire_handle(handle);
    assert(live_pins == 0);
}
