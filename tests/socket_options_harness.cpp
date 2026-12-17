// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

using socket_setsockopt_fn = int (*)(void *, int, int, const void *, socklen_t);
struct socket_provider_t { void *create; void *close; };
struct socketfs_handle_t { socket_provider_t provider; void *socket; socket_setsockopt_fn setsockopt; };
constexpr unsigned file_socket = 0x200;
struct Node { unsigned type; void *handle; };
struct fd_file_handle { Node *node; };
int pins = 0, spin_depth = 0, core_depth = 0, updates = 0;
bool fail_copy = false;
socket_provider_t g_socket_provider_data{};
socket_setsockopt_fn g_socket_provider_setter = nullptr;
bool g_socket_provider_ready = false;
int g_socket_provider_lock;
void spin_lock(int *) { assert(!spin_depth); ++spin_depth; }
void spin_unlock(int *) { assert(spin_depth == 1); --spin_depth; }
bool socketfs_provider_valid(const socket_provider_t *p) { return p && p->create && p->close; }
socketfs_handle_t object{};
bool socketfs_accessible(const socketfs_handle_t *handle) { return pins && handle == &object; }
void *const unix_create = reinterpret_cast<void *>(4);
int unix_setsockopt(void *, int, int, const void *, socklen_t)
{
    assert(false && "Internet socket option reached the Unix provider");
    return -ENOPROTOOPT;
}
Node node{file_socket, &object};
fd_file_handle descriptor{&node};
struct FdOperation
{
    bool active = false;
    int acquire(int fd) { if (fd != 7) return -EBADF; ++pins; active = true; return 0; }
    fd_file_handle *get() { assert(active); return &descriptor; }
    ~FdOperation() { if (active) --pins; }
};
socketfs_handle_t *socketfs_get_handle(Node *n) { return static_cast<socketfs_handle_t *>(n->handle); }
void *current_user_pagedir() { return nullptr; }
bool user_range_mapped(void *, const void *p, size_t) { return uintptr_t(p) >= 4096; }
bool copy_from_user_pagedir(void *, void *out, const void *in, size_t count)
{
    assert(!spin_depth && !core_depth && pins);
    if (fail_copy || uintptr_t(in) < 4096) return false;
    memcpy(out, in, count); return true;
}
struct PCB { unsigned options = 0; bool nodelay = false; int state = 0; } pcb;
struct Connection { struct { PCB *ip; PCB *tcp; } pcb; int kind; } connection{{&pcb, &pcb}, 1};
struct xj380_lwip_socket_t { Connection *conn; } socket_object{&connection};
constexpr unsigned SOF_REUSEADDR = 4;
constexpr int NETCONN_TCP = 1;
constexpr int LISTEN = 1;
#define NETCONNTYPE_GROUP(kind) (kind)
int netconn_type(Connection *c) { return c->kind; }
void lock_core() { assert(!spin_depth && !core_depth); ++core_depth; }
void unlock_core() { assert(core_depth == 1); --core_depth; }
#define LOCK_TCPIP_CORE() lock_core()
#define UNLOCK_TCPIP_CORE() unlock_core()
void ip_set_option(PCB *p, unsigned flag) { assert(core_depth); p->options |= flag; ++updates; }
void ip_reset_option(PCB *p, unsigned flag) { assert(core_depth); p->options &= ~flag; ++updates; }
void tcp_nagle_disable(PCB *p) { assert(core_depth); p->nodelay = true; ++updates; }
void tcp_nagle_enable(PCB *p) { assert(core_depth); p->nodelay = false; ++updates; }
#define EXPORT_SYMBOL(name)
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define sys_(name, ...) uint64_t sys_##name(__VA_ARGS__)
#include "socket_options.inc"

int delivered_value = 0;
const void *user_value = nullptr;
int checked_setter(void *socket, int level, int option, const void *value, socklen_t size)
{
    assert(pins == 2 && !spin_depth && value != user_value);
    delivered_value = *static_cast<const int *>(value);
    return xj380_provider_setsockopt(socket, level, option, value, size);
}

int main()
{
    socket_provider_t provider{reinterpret_cast<void *>(1), reinterpret_cast<void *>(2)};
    assert(socket_provider_register_with_options(nullptr, checked_setter) == -EINVAL);
    assert(!socket_provider_register_with_options(&provider, checked_setter));
    assert(g_socket_provider_ready && socketfs_snapshot_setter(&provider) == checked_setter);
    socket_provider_t other{reinterpret_cast<void *>(3), reinterpret_cast<void *>(2)};
    assert(!socketfs_snapshot_setter(&other));
    object = {provider, &socket_object, socketfs_snapshot_setter(&provider)};
    int value = 1;
    user_value = &value;
    assert(sys_setsockopt(7, SOL_SOCKET, SO_PASSCRED, &value, sizeof(value)) == uint64_t(-ENOPROTOOPT));
    assert(!sys_setsockopt(7, SOL_SOCKET, SO_REUSEADDR, &value, sizeof(value)));
    assert(pcb.options == SOF_REUSEADDR && delivered_value == 1);
    value = 0;
    assert(!sys_setsockopt(7, SOL_SOCKET, SO_REUSEADDR, &value, sizeof(value)) && !pcb.options);
    value = 1;
    for (int option : {SO_KEEPALIVE, SO_BROADCAST, 999})
        assert(!sys_setsockopt(7, SOL_SOCKET, option, &value, sizeof(value)));
    assert(!pcb.options);
    assert(!sys_setsockopt(7, IPPROTO_TCP, TCP_NODELAY, &value, sizeof(value)) && pcb.nodelay);
    value = 0;
    assert(!sys_setsockopt(7, IPPROTO_TCP, TCP_NODELAY, &value, sizeof(value)) && !pcb.nodelay);
    value = -1;
    assert(!sys_setsockopt(7, IPPROTO_TCP, TCP_NODELAY, &value, sizeof(value)) && pcb.nodelay);
    value = 0;
    assert(!sys_setsockopt(7, IPPROTO_TCP, TCP_NODELAY, &value, sizeof(value)) && !pcb.nodelay);
    int before = updates;
    assert(sys_setsockopt(7, IPPROTO_TCP, TCP_NODELAY, &value, 1) == uint64_t(-EINVAL));
    assert(sys_setsockopt(7, IPPROTO_TCP, TCP_NODELAY, nullptr, 4) == uint64_t(-EFAULT));
    fail_copy = true;
    assert(sys_setsockopt(7, IPPROTO_TCP, TCP_NODELAY, &value, 4) == uint64_t(-EFAULT));
    fail_copy = false;
    assert(!sys_setsockopt(7, SOL_SOCKET, 999, &value, sizeof(value)));
    assert(xj380_provider_setsockopt(&socket_object, SOL_SOCKET, 999, &value, sizeof(value)) == -ENOPROTOOPT);
    assert(sys_setsockopt(7, SOL_SOCKET, SO_REUSEADDR, &value, 1) == uint64_t(-EINVAL));
    assert(sys_setsockopt(7, SOL_SOCKET, SO_REUSEADDR, &value, 4097) == uint64_t(-EINVAL));
    assert(sys_setsockopt(7, SOL_SOCKET, SO_REUSEADDR, nullptr, 4) == uint64_t(-EFAULT));
    assert(sys_setsockopt(7, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<void *>(1), 4) == uint64_t(-EFAULT));
    fail_copy = true;
    assert(sys_setsockopt(7, SOL_SOCKET, SO_REUSEADDR, &value, 4) == uint64_t(-EFAULT));
    fail_copy = false;
    assert(sys_setsockopt(8, SOL_SOCKET, SO_REUSEADDR, &value, 4) == uint64_t(-EBADF));
    node.type = 0;
    assert(sys_setsockopt(7, SOL_SOCKET, SO_REUSEADDR, &value, 4) == uint64_t(-ENOTSOCK));
    node.type = file_socket;
    connection.kind = 2;
    assert(sys_setsockopt(7, IPPROTO_TCP, TCP_NODELAY, &value, 4) == uint64_t(-ENOPROTOOPT));
    connection.kind = 1;
    pcb.state = LISTEN;
    assert(sys_setsockopt(7, IPPROTO_TCP, TCP_NODELAY, &value, 4) == uint64_t(-EINVAL));
    pcb.state = 0;
    connection.pcb.tcp = nullptr;
    assert(sys_setsockopt(7, IPPROTO_TCP, TCP_NODELAY, &value, 4) == uint64_t(-ENOPROTOOPT));
    connection.pcb.tcp = &pcb;
    assert(!socket_provider_register(&provider));
    assert(!socketfs_snapshot_setter(&provider));
    // An existing socket retains its extension after provider replacement.
    assert(object.setsockopt == checked_setter);
    object.setsockopt = nullptr;
    assert(sys_setsockopt(7, SOL_SOCKET, SO_REUSEADDR, &value, 4) == uint64_t(-ENOPROTOOPT));
    assert(!pins && !spin_depth && !core_depth && updates == before);
}
