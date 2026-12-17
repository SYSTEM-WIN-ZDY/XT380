// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <string>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <vector>

using u8_t = uint8_t;
using u16_t = uint16_t;
using err_t = int;

constexpr err_t ERR_OK            = 0;
constexpr err_t ERR_WOULDBLOCK    = -1;
constexpr err_t ERR_CLSD          = -2;
constexpr u8_t  NETCONN_DONTBLOCK  = 1;
constexpr u8_t  NETCONN_NOAUTORCVD = 2;
constexpr u8_t  NETCONN_NOFIN      = 4;
constexpr int   NETCONN_CONNECT    = 1;
constexpr int   linux_peek         = MSG_PEEK;

#define MIN(a, b) ((a) < (b) ? (a) : (b))

struct pbuf
{
    std::string data;
    u16_t       tot_len;
};

struct netbuf
{
    std::string data;
    int         port;
};

struct netconn
{
    std::deque<pbuf *>  recvmbox;
    std::deque<pbuf *>  acceptmbox;
    std::vector<size_t> window_updates;
    bool                fin_pending = false;
    int                 state = 0, pending_err = 0;
    bool                udp = false;
    netbuf             *datagram = nullptr;
};

struct xj380_lwip_socket_t
{
    netconn *conn;
    pbuf    *rx_buf = nullptr;
    netbuf  *rx_datagram = nullptr;
    bool     receiving = false, is_listener = false;
};

static bool netserver_trace_allowed() { return false; }
static bool netserver_error_allowed() { return false; }
static void netserver_note_wouldblock() {}
static void netserver_log(const char *, ...) {}
static bool xj380_mbox_has_data(const std::deque<pbuf *> *mbox) { return !mbox->empty(); }
static bool netconn_is_nonblocking(const netconn *) { return true; }
static int xj380_err_to_errno(err_t error) { return error == ERR_WOULDBLOCK ? -EAGAIN : -EIO; }

static err_t netconn_recv_tcp_pbuf_flags(netconn *conn, pbuf **buffer, u8_t flags)
{
    assert((flags & (NETCONN_DONTBLOCK | NETCONN_NOAUTORCVD)) == (NETCONN_DONTBLOCK | NETCONN_NOAUTORCVD));
    if (!conn->recvmbox.empty())
    {
        *buffer = conn->recvmbox.front();
        conn->recvmbox.pop_front();
        return ERR_OK;
    }
    if (!conn->fin_pending || (flags & NETCONN_NOFIN)) return ERR_WOULDBLOCK;
    conn->fin_pending = false;
    return ERR_CLSD;
}

static void pbuf_copy_partial(pbuf *buffer, void *out, u16_t length, u16_t offset)
{
    std::memcpy(out, buffer->data.data() + offset, length);
}

static pbuf *pbuf_free_header(pbuf *buffer, u16_t length)
{
    buffer->data.erase(0, length);
    buffer->tot_len -= length;
    return buffer;
}

static void pbuf_free(pbuf *buffer) { delete buffer; }
static void netconn_tcp_recvd(netconn *conn, size_t bytes) { conn->window_updates.push_back(bytes); }

static bool xj380_socket_is_udp(xj380_lwip_socket_t *socket) { return socket->conn->udp; }
static void scheduler_sleep_ns(uint64_t) { assert(false && "per-call nonblocking receive slept"); }
static void netconn_delete(netconn *) {}
static int deleted;
static void netbuf_delete(netbuf *buf) { ++deleted; delete buf; }
static size_t netbuf_len(netbuf *buf) { return buf->data.size(); }
static void netbuf_copy_partial(netbuf *buf, void *out, size_t size, size_t offset)
{
    memcpy(out, buf->data.data() + offset, size);
}

static err_t netconn_recv_udp_raw_netbuf_flags(netconn *conn, netbuf **out, u8_t flags)
{
    assert(flags & NETCONN_DONTBLOCK);
    if (!conn->datagram) return ERR_WOULDBLOCK;
    *out = conn->datagram;
    conn->datagram = nullptr;
    return ERR_OK;
}

static int netbuf_fromaddr(netbuf *) { return 1; }
static int netbuf_fromport(netbuf *buf) { return buf->port; }
static void xj380_ip_to_sockaddr(int, int port, sockaddr *address, socklen_t *length)
{
    address->sa_data[0] = char(port);
    *length = sizeof(*address);
}

struct Provider
{
    int create;
    ssize_t (*recvfrom)(void *, void *, size_t, uint64_t, sockaddr *, socklen_t *);
    ssize_t (*sendto)(void *, const void *, size_t, uint64_t, const sockaddr *, socklen_t);
};

constexpr int unix_create = 4;
constexpr Provider route_netlink_provider{3, nullptr, nullptr};
struct socketfs_handle_t { Provider provider; void *socket; };
struct Node { uint64_t flags; socketfs_handle_t *handle; };
struct fd_file_handle { Node *node; };
static Node node{};
static fd_file_handle file{&node};
static bool socketfs_is_socket_fd(int fd, fd_file_handle **out) { *out = &file; return fd == 3; }
static socketfs_handle_t *socketfs_get_handle(Node *value) { return value->handle; }
static bool socketfs_accessible(socketfs_handle_t *) { return true; }
static void socketfs_sync_flags(socketfs_handle_t *, uint64_t status) { assert(status == node.flags); }
static ssize_t check_send(void *, const void *, size_t size, uint64_t flags, const sockaddr *, socklen_t)
{
    assert(flags == O_NONBLOCK);
    return ssize_t(size);
}

using page_directory_t = int;
static page_directory_t page;
static page_directory_t *current_user_pagedir() { return &page; }
static bool copy_from_user_pagedir(int *, void *dst, const void *src, size_t bytes)
{
    memcpy(dst, src, bytes);
    return true;
}

#define copy_to_user_pagedir copy_from_user_pagedir
#define SYSCALL_FAULT_(n) uint64_t(-(n))
#define sys_(name, ...) static int64_t sys_##name(__VA_ARGS__)
constexpr size_t USER_IOV_MAX = 1024, USER_IO_BOUNCE_BYTES = 65536;
struct FdOperation
{
    int acquire(int fd) { return fd == 3 ? 0 : -EBADF; }
    fd_file_handle *get() { return &file; }
};

static bool socket_unix_stream(fd_file_handle *) { return false; }
static bool socket_unix_seqpacket(fd_file_handle *) { return false; }
static int unix_message_receive_user(fd_file_handle *, msghdr &, msghdr *, uint64_t) { std::abort(); }
static int get_current_task() { return 1; }
static bool task_fs_is_restricted(int) { return false; }
static bool checked_mul_size(size_t a, size_t b, size_t *out) { return !__builtin_mul_overflow(a, b, out); }

#include "tcp_receive_production.inc"

static void test_message_flags()
{
    netconn conn;
    xj380_lwip_socket_t endpoint{&conn};
    socketfs_handle_t handle{{1, xj380_provider_recvfrom, check_send}, &endpoint};
    node = {O_RDWR, &handle};
    char data[8] = {};
    iovec fragments[] = {{data, 1}, {nullptr, 0}, {data + 1, 2}};
    msghdr msg{};
    msg.msg_iov = fragments;
    msg.msg_iovlen = 3;
    assert(socket_sendto(3, data, 1, MSG_DONTWAIT | MSG_NOSIGNAL, nullptr, 0) == 1);
    assert(socket_recvfrom(3, data, 1, MSG_DONTWAIT, nullptr, nullptr) == -EAGAIN);
    assert(node.flags == O_RDWR && !endpoint.receiving);
    endpoint.receiving = true;
    assert(socket_recvfrom(3, data, 1, MSG_DONTWAIT, nullptr, nullptr) == -EAGAIN);
    endpoint.receiving = false;

    // Linux MSG_PEEK differs from the lwIP value and aliases O_RDWR.
    conn.recvmbox.push_back(new pbuf{"abcd", 4});
    node.flags |= O_NONBLOCK;
    for (int i = 0; i < 2; ++i)
    {
        assert(socket_recvfrom(3, data, 1, linux_peek, nullptr, nullptr) == 1 && data[0] == 'a');
        assert(sys_recvmsg(3, &msg, linux_peek) == 3 && !memcmp(data, "abc", 3));
        assert(xj380_provider_poll(&endpoint, EPOLLIN) == EPOLLIN && conn.window_updates.empty());
    }
    assert(socket_recvfrom(3, data, 2, 0, nullptr, nullptr) == 2 && !memcmp(data, "ab", 2));
    assert(xj380_provider_read(&endpoint, data, 2, node.flags) == 2 && !memcmp(data, "cd", 2));
    assert((conn.window_updates == std::vector<size_t>{2, 2}));
    assert(xj380_provider_poll(&endpoint, EPOLLIN) == 0);

    conn.udp = true;
    node.flags = O_RDWR;
    assert(sys_recvmsg(3, &msg, MSG_DONTWAIT) == -EAGAIN && node.flags == O_RDWR);
    conn.datagram = new netbuf{"hello", 42};
    sockaddr peer{};
    msg.msg_name = &peer;
    msg.msg_namelen = sizeof(peer);
    assert(sys_recvmsg(3, &msg, linux_peek | MSG_DONTWAIT) == 3 && !memcmp(data, "hel", 3));
    assert(peer.sa_data[0] == 42 && !deleted && xj380_provider_poll(&endpoint, EPOLLIN) == EPOLLIN);
    conn.datagram = new netbuf{"next", 43};
    assert(socket_recvfrom(3, data, sizeof(data), linux_peek, nullptr, nullptr) == 5 && !memcmp(data, "hello", 5));
    assert(sys_recvmsg(3, &msg, 0) == 3 && !memcmp(data, "hel", 3) && peer.sa_data[0] == 42);
    assert(deleted == 1 && conn.datagram && !endpoint.rx_datagram);
    assert(xj380_provider_read(&endpoint, data, sizeof(data), O_NONBLOCK) == 4 && !memcmp(data, "next", 4));
    assert(deleted == 2 && !conn.datagram && !endpoint.rx_datagram);
    auto *closing = static_cast<xj380_lwip_socket_t *>(calloc(1, sizeof(xj380_lwip_socket_t)));
    closing->conn = &conn;
    conn.datagram = new netbuf{"", 44};
    assert(xj380_provider_recvfrom(closing, data, 1, MSG_PEEK | O_NONBLOCK, nullptr, nullptr) == 0);
    assert(!xj380_provider_close(closing) && deleted == 3);
}

int main()
{
    test_message_flags();
    netconn batch;
    xj380_lwip_socket_t socket{&batch};
    char out[8] = {};
    assert(xj380_socket_read_impl(&socket, out, sizeof(out), O_NONBLOCK, true) == -EAGAIN);

    batch.recvmbox = {new pbuf{"ab", 2}, new pbuf{"cdef", 4}, new pbuf{"gh", 2}};
    batch.fin_pending = true;
    assert(xj380_socket_read_impl(&socket, out, 4, O_NONBLOCK, true) == 4);
    assert(std::memcmp(out, "abcd", 4) == 0 && socket.rx_buf && socket.rx_buf->tot_len == 2);
    assert(xj380_socket_read_impl(&socket, out, sizeof(out), O_NONBLOCK, true) == 4);
    assert(std::memcmp(out, "efgh", 4) == 0 && !socket.rx_buf && batch.fin_pending);
    assert(xj380_socket_read_impl(&socket, out, sizeof(out), O_NONBLOCK, true) == 0);
    assert(!batch.fin_pending && (batch.window_updates == std::vector<size_t>{4, 4}));

    batch.recvmbox = {new pbuf{"ij", 2}, new pbuf{"kl", 2}};
    assert(xj380_socket_read_impl(&socket, out, sizeof(out), O_NONBLOCK) == 2);
    assert(std::memcmp(out, "ij", 2) == 0 && batch.recvmbox.size() == 1);
    assert(xj380_socket_read_impl(&socket, out, sizeof(out), O_NONBLOCK) == 2);
    assert(std::memcmp(out, "kl", 2) == 0 && batch.recvmbox.empty());
}
