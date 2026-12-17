// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sys/socket.h>
struct socket_ipv4_config_t;
struct socket_netinfo_t;
#include "provider.inc"
using errno_t = int;
constexpr int EOK = 0, file_socket = 0x200, file_delete = 0x4000, O_RDWR = 2;
using socket_setsockopt_fn = int (*)(void *, int, int, const void *, socklen_t);
struct socketfs_handle_t { socket_provider_t provider; void *socket; socket_setsockopt_fn setsockopt; };
struct Node { char *name; void *child; void *handle; uint64_t size, flags; int type, fsid, mode; } root;
using vfs_node_t = Node *;
struct fd_file_handle { vfs_node_t node; size_t offset; uint64_t flags; size_t fd; };
struct Process { void *file_open = nullptr; } process;
struct Task { Process *parent_group = &process; } task;
Task *get_current_task() { return &task; }
vfs_node_t socketfs_root = &root;
int socketfs_next_id, socketfs_id = 9;
int failure, calloc_calls, closed;
std::set<void *> allocations;
void *allocate(size_t bytes) { void *value = calloc(1, bytes); assert(value); allocations.insert(value); return value; }
void dispose(void *value) { if (value) { assert(allocations.erase(value)); free(value); } }
void *checked_calloc(size_t count, size_t size)
{
    int index = ++calloc_calls;
    if ((failure == 2 && index == 1) || (failure == 3 && index == 2)) return nullptr;
    return allocate(count * size);
}
vfs_node_t vfs_node_alloc(vfs_node_t parent, const char *name)
{
    assert(!parent); // Socket descriptors are anonymous, even with a mounted socketfs.
    if (failure == 1) return nullptr;
    auto *node = static_cast<Node *>(allocate(sizeof(Node)));
    node->name = static_cast<char *>(allocate(strlen(name) + 1));
    strcpy(node->name, name);
    return node;
}
socketfs_handle_t *socketfs_get_handle(Node *node) { return static_cast<socketfs_handle_t *>(node->handle); }
socket_setsockopt_fn socketfs_snapshot_setter(const socket_provider_t *) { return nullptr; }
fd_file_handle *installed;
int fd_retire_handle(fd_file_handle *handle);
int fd_install_handle(Process *owner, fd_file_handle *handle, int minimum, bool exact)
{
    assert(owner == &process && !minimum && !exact);
    assert(handle->node->type == (file_socket | file_delete));
    if (failure == 4) return -EMFILE;
    installed = handle;
    return 0;
}
int close_impl(void *value)
{
    assert(value == &closed && closed == 0);
    ++closed;
    return 0;
}
#define free dispose
#define calloc checked_calloc
#include "socket_allocation.inc"
#undef free
#undef calloc
int fd_retire_handle(fd_file_handle *handle)
{
    socketfs_del(nullptr, handle->node);
    dispose(handle->node->name);
    dispose(handle->node);
    dispose(handle);
    return 0;
}

int main()
{
    socket_provider_t provider{}; provider.close = close_impl;
    assert(!socketfs_provider_valid(&provider)); // Local transports need no DNS/config callbacks.
    for (failure = 0; failure <= 4; ++failure)
    {
        closed = calloc_calls = 0;
        installed = nullptr;
        root.child = nullptr;
        socketfs_root = failure ? &root : nullptr;
        int result = socketfs_alloc_fd_with_provider(&closed, 0, &provider);
        assert(result == (failure == 0 ? -ENOSYS : failure == 4 ? -EMFILE : -ENOMEM));
        assert(closed == 1 && allocations.empty() && !installed && !root.child);
    }
    failure = -1; closed = calloc_calls = 0; socketfs_root = &root;
    assert(socketfs_alloc_fd_with_provider(&closed, 0, &provider) == 0);
    assert(installed->flags == O_RDWR && installed->node->flags == O_RDWR);
    fd_retire_handle(installed);
    assert(closed == 1 && allocations.empty());
    root.child = nullptr; closed = calloc_calls = 0;
    assert(socketfs_alloc_fd_with_provider(&closed, 123, &provider) == 0);
    assert(closed == 0 && installed && installed->flags == 123 && installed->node->flags == 123);
    fd_retire_handle(installed);
    assert(closed == 1 && allocations.empty());
    return 0;
}
