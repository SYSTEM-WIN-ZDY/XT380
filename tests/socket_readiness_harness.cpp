// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <netinet/in.h>
#include <sys/socket.h>

#define LWIP_IPV6 1
enum netconn_type
{
    NETCONN_TCP,
    NETCONN_UDP,
    NETCONN_TCP_IPV6,
    NETCONN_UDP_IPV6,
};

struct netconn
{
    netconn_type type;
};

static bool     g_stack_initialized, g_stack_ready;
static bool     fail_connection, fail_socket;
static unsigned attempts, connections, sockets;

static bool netserver_trace_allowed() { return false; }
static bool netserver_error_allowed() { return false; }
static void netserver_log(const char *, ...) {}
static void pbuf_free(struct pbuf *) { std::abort(); }
static void netbuf_delete(struct netbuf *) { std::abort(); }

static netconn *netconn_new(netconn_type type)
{
    assert(g_stack_initialized);
    ++attempts;
    if (fail_connection) return nullptr;
    ++connections;
    return new netconn{type};
}

static void netconn_delete(netconn *connection)
{
    assert(connection && connections);
    --connections;
    delete connection;
}

static void *checked_calloc(size_t count, size_t size)
{
    assert(connections);
    if (fail_socket) return nullptr;
    void *socket = std::calloc(count, size);
    if (socket) ++sockets;
    return socket;
}

static void checked_free(void *socket)
{
    assert(socket && sockets);
    --sockets;
    std::free(socket);
}

// No scheduler or clock is supplied. Probing on an IPC thread must never wait
// for the network worker to publish a link or acquire an address.
#define calloc checked_calloc
#define free   checked_free
#include "production.inc"
#undef free
#undef calloc

static void rejected(int domain, int type, int protocol, int error)
{
    void *socket = nullptr;
    assert(xj380_provider_create(domain, type, protocol, &socket) == error);
    assert(!socket && !connections && !sockets);
}

static void probe(int domain, int type, int protocol, netconn_type expected)
{
    void *socket = nullptr;
    assert(xj380_provider_create(domain, type, protocol, &socket) == 0);
    assert(socket && connections == 1 && sockets == 1);
    assert(static_cast<xj380_lwip_socket_t *>(socket)->conn->type == expected);
    assert(xj380_provider_close(socket) == 0 && !connections && !sockets);
}

int main()
{
    assert(xj380_provider_create(AF_INET, SOCK_STREAM, 0, nullptr) == -EINVAL);
    assert(xj380_provider_close(nullptr) == -EINVAL);
    for (int i = 0; i < 1000; ++i)
    {
        rejected(AF_INET, SOCK_STREAM, 0, -ENETDOWN);
        rejected(AF_INET6, SOCK_DGRAM, IPPROTO_UDP, -ENETDOWN);
    }
    assert(!attempts);

    g_stack_initialized = true;
    rejected(AF_UNIX, SOCK_STREAM, 0, -EAFNOSUPPORT);
    rejected(AF_INET, SOCK_RAW, 0, -EAFNOSUPPORT);
    rejected(AF_INET, SOCK_DGRAM, IPPROTO_TCP, -EPROTONOSUPPORT);
    rejected(AF_INET6, SOCK_STREAM, IPPROTO_UDP, -EPROTONOSUPPORT);
    assert(!attempts);

    fail_connection = true;
    rejected(AF_INET, SOCK_STREAM, 0, -ENOMEM);
    fail_connection = false;
    fail_socket     = true;
    rejected(AF_INET6, SOCK_DGRAM, 0, -ENOMEM);
    fail_socket = false;
    assert(attempts == 2);

    // No carrier initially, then link up and down without reinitializing lwIP.
    for (int phase = 0; phase < 3; ++phase)
    {
        g_stack_ready = phase == 1;
        for (int i = 0; i < 1000; ++i)
        {
            probe(AF_INET, SOCK_STREAM, IPPROTO_TCP, NETCONN_TCP);
            probe(AF_INET, SOCK_DGRAM, 0, NETCONN_UDP);
            probe(AF_INET6, SOCK_STREAM, 0, NETCONN_TCP_IPV6);
            probe(AF_INET6, SOCK_DGRAM, IPPROTO_UDP, NETCONN_UDP_IPV6);
        }
    }
    puts("socket readiness: prompt stack errors, link-independent probes and allocation cleanup PASS");
}
