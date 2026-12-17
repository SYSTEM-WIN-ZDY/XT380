// SPDX-License-Identifier: Apache-2.0
// Native transport adapter for testing the production TLS/HTTP SDK. Connections
// are restricted to loopback; the crypto library and state machines are real.
#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mbedtls/x509_crt.h>
#include <memory>
#include <mutex>
#include <net/xnet_address.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/random.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <xhttp.h>
#include <xnet_dns.h>
#include <xnet_runtime.h>
static bool     ipv6;
static unsigned alternate_queries;

static std::atomic<bool>     entropy_failure(false), invalid_clock(false), block_send(false);
static std::atomic<unsigned> receiving(0);
static std::atomic<unsigned> socket_opens(0);
static std::string blocked_ca_path;
static std::string mapped_default_ca;
static unsigned default_ca_mode;
extern "C" int               xapi_test_hardware_random(void *, uint32_t);
extern "C" int               xapi_secure_random(void *p, uint32_t n)
{
    return entropy_failure ? -EIO : xapi_test_hardware_random(p, n);
}
extern "C" int xapi_test_clock_gettime(clockid_t id, struct timespec *out)
{
    int result = clock_gettime(id, out);
    if (!result && id == CLOCK_REALTIME && invalid_clock) out->tv_sec = 0;
    return result;
}
extern "C" uint64_t enter_syscall(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t, uint64_t, uint64_t)
{
    if (nr == 318) { ssize_t got = ::getrandom(reinterpret_cast<void *>(a), b, c); return got < 0 ? uint64_t(-errno) : uint64_t(got); }
    if (nr == 39) return getpid();
    if (nr == 24 || nr == 7430)
    {
        std::this_thread::yield();
        return 0;
    }
    long result = -1;
    if (nr == 2)
    {
        const char *path = reinterpret_cast<const char *>(a);
        if (!blocked_ca_path.empty() && blocked_ca_path == path) return uint64_t(-EACCES);
        if (!mapped_default_ca.empty() && !std::strcmp(path, "/etc/ssl/certs/ca-certificates.crt"))
        {
            if (default_ca_mode == 2) return uint64_t(-ENOENT);
            if (default_ca_mode == 3) return uint64_t(-EACCES);
            path = mapped_default_ca.c_str();
        }
        else if (!mapped_default_ca.empty() && !std::strcmp(path, "/etc/ssl/cert.pem"))
            path = mapped_default_ca.c_str();
        result = open(path, int(b), int(c));
    }
    else if (nr == 0)
        result = read(int(a), reinterpret_cast<void *>(b), size_t(c));
    else if (nr == 3)
        result = close(int(a));
    else { errno = ENOSYS; }
    return result < 0 ? uint64_t(-errno) : uint64_t(result);
}

struct Native
{
    unsigned          kind;
    int               fd = -1, state = XNET_CREATED, result = 0;
    std::atomic<bool> signaled{false};
    XNetEndpoint      peer = {};
    explicit Native(unsigned type) : kind(type) {}
    ~Native()
    {
        if (fd >= 0) ::close(fd);
    }
};
static std::map<uint64_t, std::shared_ptr<Native>> objects;
static std::mutex                                  table_mutex;
static uint64_t                                    next_handle = 100;
static std::shared_ptr<Native>                     get(uint64_t h)
{
    std::lock_guard<std::mutex> lock(table_mutex);
    auto                        it = objects.find(h);
    return it == objects.end() ? nullptr : it->second;
}
static XNetResult add(std::shared_ptr<Native> object, uint64_t *out)
{
    std::lock_guard<std::mutex> lock(table_mutex);
    *out          = ++next_handle;
    objects[*out] = object;
    return 0;
}
static bool empty()
{
    std::lock_guard<std::mutex> lock(table_mutex);
    return objects.empty();
}
extern "C" XNetResult xapi_NetParseAddress(const char *text, XNetAddress *out)
{
    return xnet_address::parse(text, out);
}
extern "C" XNetResult xapi_NetCreateCancel(XNetHandle *out)
{
    return add(std::make_shared<Native>(1), out);
}
extern "C" XNetResult xapi_NetSignalCancel(XNetHandle h)
{
    auto n = get(h);
    if (!n || n->kind != 1) return -EBADF;
    n->signaled = true;
    return 0;
}
extern "C" XNetResult xapi_NetClose(XNetHandle h)
{
    std::lock_guard<std::mutex> lock(table_mutex);
    return objects.erase(h) ? 0 : -EBADF;
}
extern "C" XNetResult xapi_NetOpen(const XNetOpenDesc *desc, XNetHandle *out)
{
    if (desc->family != XNET_IPV4 && desc->family != XNET_IPV6) return -EAFNOSUPPORT;
    auto n = std::make_shared<Native>(2);
    n->fd  = socket(desc->family == XNET_IPV6 ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (n->fd < 0) return -errno;
    ++socket_opens;
    return add(n, out);
}
extern "C" XNetResult xapi_NetConnect(XNetHandle h, const XNetEndpoint *peer, const XNetIoOptions *)
{
    auto n = get(h);
    if (!n) return -EBADF;
    sockaddr_storage storage = {};
    socklen_t        bytes;
    if (peer->address.family == XNET_IPV6)
    {
        if (std::memcmp(peer->address.bytes, &in6addr_loopback, 16)) return -EACCES;
        auto *address        = reinterpret_cast<sockaddr_in6 *>(&storage);
        address->sin6_family = AF_INET6;
        address->sin6_port   = htons(peer->port);
        std::memcpy(&address->sin6_addr, peer->address.bytes, 16);
        bytes = sizeof(*address);
    }
    else
    {
        if (peer->address.family != XNET_IPV4 || peer->address.bytes[0] != 127) return -EACCES;
        auto *address       = reinterpret_cast<sockaddr_in *>(&storage);
        address->sin_family = AF_INET;
        address->sin_port   = htons(peer->port);
        std::memcpy(&address->sin_addr, peer->address.bytes, 4);
        bytes = sizeof(*address);
    }
    n->peer    = *peer;
    int result = connect(n->fd, reinterpret_cast<sockaddr *>(&storage), bytes);
    if (result == 0)
    {
        n->state = XNET_CONNECTED;
        return 0;
    }
    if (errno == EINPROGRESS)
    {
        n->state = XNET_CONNECTING;
        return -EINPROGRESS;
    }
    n->state  = XNET_FAILED;
    n->result = -errno;
    return n->result;
}
extern "C" XNetResult xapi_NetQuery(XNetHandle h, XNetSocketInfo *info)
{
    auto n = get(h);
    if (!n) return -EBADF;
    if (n->state == XNET_CONNECTING)
    {
        pollfd fd = {n->fd, POLLOUT, 0};
        if (poll(&fd, 1, 0) > 0)
        {
            int       error = 0;
            socklen_t bytes = sizeof(error);
            assert(!getsockopt(n->fd, SOL_SOCKET, SO_ERROR, &error, &bytes));
            n->result = -error;
            n->state  = error ? XNET_FAILED : XNET_CONNECTED;
        }
    }
    info->state             = unsigned(n->state);
    info->connection_result = n->result;
    return 0;
}
extern "C" XNetResult xapi_NetResolveStart(const XNetResolveDesc *desc, XNetHandle *out)
{
    if (std::strcmp(desc->hostname, "localhost")) return -ENOENT;
    auto n                   = std::make_shared<Native>(3);
    n->peer.address.family   = XNET_IPV4;
    n->peer.address.bytes[0] = 127;
    n->peer.address.bytes[3] = 1;
    n->peer.port             = desc->port;
    if (desc->family == XNET_IPV6)
    {
        ++alternate_queries;
        assert(!xapi_NetParseAddress("::1", &n->peer.address));
    }
    return add(n, out);
}
extern "C" XNetResult xapi_NetResolveGetResult(XNetHandle h, XNetEndpoint *out, uint32_t, uint32_t *required)
{
    auto n = get(h);
    if (!n) return -EBADF;
    *out      = n->peer;
    *required = 1;
    return 0;
}
extern "C" XNetResult xapi_NetSend(XNetHandle h, const void *p, uint64_t size, const XNetIoOptions *)
{
    auto n = get(h);
    if (!n) return -EBADF;
    if (block_send) return -EAGAIN;
    if (size > 197) size = 197;
    ssize_t result = send(n->fd, p, size_t(size), MSG_NOSIGNAL);
    return result < 0 ? -errno : result;
}
extern "C" XNetResult xapi_NetReceive(XNetHandle h, void *p, uint64_t size, const XNetIoOptions *)
{
    auto n = get(h);
    if (!n) return -EBADF;
    ++receiving;
    if (size > 113) size = 113;
    ssize_t result = recv(n->fd, p, size_t(size), 0);
    return result < 0 ? -errno : result;
}
extern "C" XNetResult xapi_NetWaitMany(XNetWaitItem *items, uint32_t count, const XNetIoOptions *io)
{
    auto start = std::chrono::steady_clock::now();
    for (;;)
    {
        if (io && io->cancel)
        {
            auto n = get(io->cancel);
            if (!n || n->kind != 1) return -EBADF;
            if (n->signaled) return XNET_CANCELLED;
        }
        unsigned ready = 0;
        for (unsigned i = 0; i < count; ++i)
        {
            auto n         = get(items[i].object);
            items[i].ready = 0;
            if (!n)
                items[i].ready = XNET_INVALID;
            else if (n->kind == 1)
            {
                if (n->signaled) items[i].ready = XNET_DONE;
            }
            else if (n->kind == 3)
                items[i].ready = XNET_DONE;
            else
            {
                short mask = 0;
                if (items[i].events & XNET_READABLE) mask |= POLLIN;
                if (items[i].events & (XNET_WRITABLE | XNET_CONNECTION_READY)) mask |= POLLOUT;
                pollfd fd = {n->fd, mask, 0};
                assert(poll(&fd, 1, 0) >= 0);
                if (fd.revents & (POLLIN | POLLHUP)) items[i].ready |= XNET_READABLE;
                if (fd.revents & POLLOUT) items[i].ready |= items[i].events & (XNET_WRITABLE | XNET_CONNECTION_READY);
                if (fd.revents & POLLERR) items[i].ready |= XNET_ERROR;
                if (fd.revents & POLLNVAL) items[i].ready |= XNET_INVALID;
            }
            ready += items[i].ready != 0;
        }
        if (ready || !io || !io->timeout_ms) return ready;
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
        if (io->timeout_ms > 0 && elapsed.count() >= io->timeout_ms) return 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

static std::string   trust;
static int           ports[7];
static XNetIoOptions blocking = {sizeof(blocking), 1, 3000, 0, 0};
static XTlsHandle    tls_start(int port, const char *name = "localhost", XNetHandle token = 0)
{
    XTlsConnectDesc desc = {};
    desc.size            = sizeof(desc);
    desc.version         = 1;
    desc.host            = "localhost";
    desc.server_name     = name;
    desc.port            = unsigned(port);
    desc.ca_data         = trust.data();
    desc.ca_bytes        = trust.size();
    desc.cancel          = token;
    XTlsHandle h;
    assert(!xapi_TlsConnectStart(&desc, &h));
    return h;
}
static XTlsPeerInfo tls_info(XTlsHandle h)
{
    XTlsPeerInfo info = {};
    info.size         = sizeof(info);
    info.version      = 1;
    assert(!xapi_TlsGetPeerInfo(h, &info));
    return info;
}
static void ready(XTlsHandle h, const char *protocol = nullptr)
{
    uint32_t   events;
    XNetResult n    = xapi_TlsWait(h, XTLS_EVENT_READY, &blocking, &events);
    auto       info = tls_info(h);
    if (!(n == 1 && (events & XTLS_EVENT_READY)))
        std::fprintf(stderr, "TLS failed: n=%ld state=%u result=%ld failure=%u backend=%d verify=%u\n", long(n),
                     info.state, long(info.result), info.failure, info.backend_error, info.verify_flags);
    assert(n == 1 && (events & XTLS_EVENT_READY));
    if (protocol) assert(!std::strcmp(info.protocol, protocol));
}
static void send_all(XTlsHandle h, const std::string &request)
{
    size_t sent = 0;
    while (sent < request.size())
    {
        auto n = xapi_TlsSend(h, request.data() + sent, request.size() - sent, &blocking);
        assert(n > 0);
        sent += size_t(n);
    }
}
static std::string tls_read(XTlsHandle h, XNetResult *last = nullptr)
{
    std::string result;
    char        buffer[23];
    XNetResult  n;
    while ((n = xapi_TlsReceive(h, buffer, sizeof(buffer), &blocking)) > 0)
        result.append(buffer, size_t(n));
    if (last)
        *last = n;
    else
        assert(n == 0);
    return result;
}
static XHttpHandle http_start(const char *path, int port, bool secure = true, const std::string &body = "",
                              uint32_t flags = 0, const char *ca_file = nullptr,
                              const std::string *inline_ca = nullptr, bool system_ca = false)
{
    std::string url =
        std::string(secure ? "https" : "http") + (ipv6 ? "://[::1]:" : "://127.0.0.1:") + std::to_string(port) + path;
    XHttpRequestDesc desc = {};
    desc.size             = sizeof(desc);
    desc.version          = 1;
    desc.url              = url.c_str();
    desc.method           = body.empty() ? "GET" : "POST";
    desc.body             = body.data();
    desc.body_bytes       = body.size();
    desc.max_redirects    = 3;
    desc.flags            = flags;
    if (ca_file)
        desc.ca_file = ca_file;
    else if (!system_ca)
    {
        const std::string &ca = inline_ca ? *inline_ca : trust;
        desc.ca_data = ca.data();
        desc.ca_bytes = ca.size();
    }
    XHttpHandle h;
    assert(!xapi_HttpRequestStart(&desc, &h));
    return h;
}
static std::string http_read(XHttpHandle h, XNetResult *last = nullptr)
{
    std::string result;
    char        buffer[19];
    XNetResult  n;
    while ((n = xapi_HttpRead(h, buffer, sizeof(buffer), &blocking)) > 0)
        result.append(buffer, size_t(n));
    if (last)
        *last = n;
    else
        assert(n == 0);
    return result;
}

static void write_trust(const std::string &path, const std::string &data)
{
    FILE *file = std::fopen(path.c_str(), "wb");
    assert(file);
    assert(std::fwrite(data.data(), 1, data.size(), file) == data.size());
    assert(!std::fclose(file));
}

int main(int argc, char **argv)
{
    assert(argc == 10);
    ipv6       = std::atoi(argv[9]);
    FILE *file = std::fopen(argv[1], "rb");
    assert(file);
    char   bytes[4096];
    size_t n;
    while ((n = std::fread(bytes, 1, sizeof(bytes), file)))
        trust.append(bytes, n);
    std::fclose(file);
    for (int i = 0; i < 7; ++i)
        ports[i] = std::atoi(argv[i + 2]);
    const std::string payload("a\0b\xffz", 5);
    for (int i = 0; i < 2; ++i)
    {
        XTlsHandle h = tls_start(ports[i]);
        ready(h, i ? "TLSv1.2" : "TLSv1.3");
        send_all(h, "GET /binary HTTP/1.1\r\nHost: localhost\r\n\r\n");
        auto reply = tls_read(h);
        assert(reply.substr(reply.size() - 5) == payload);
        assert(!xapi_TlsShutdown(h, &blocking));
        assert(!xapi_TlsClose(h));
        assert(empty());
    }
    for (int i = 0; i < 4; ++i)
    {
        XTlsHandle h = tls_start(i == 0 ? ports[0] : ports[i + 1], i ? "localhost" : "wrong.test");
        uint32_t   events;
        assert(xapi_TlsWait(h, XTLS_EVENT_READY, &blocking, &events) == 1 && (events & XTLS_ERROR));
        auto           info   = tls_info(h);
        const unsigned flag[] = {XTLS_CERT_NAME, XTLS_CERT_EXPIRED, XTLS_CERT_FUTURE, XTLS_CERT_UNTRUSTED};
        assert(info.result == -EACCES && info.failure == XTLS_FAILURE_VERIFY && (info.verify_flags & flag[i]));
        assert(!xapi_TlsClose(h));
        assert(empty());
    }
    // Hardware entropy failure and an unset real-time clock fail closed.
    for (int i = 0; i < 2; ++i)
    {
        entropy_failure = i == 0;
        invalid_clock   = i == 1;
        XTlsHandle h    = tls_start(ports[0]);
        uint32_t   events;
        assert(xapi_TlsWait(h, XTLS_EVENT_READY, &blocking, &events) == 1 && (events & XTLS_ERROR));
        assert(tls_info(h).failure == (i ? XTLS_FAILURE_CLOCK : XTLS_FAILURE_ENTROPY));
        assert(!xapi_TlsClose(h));
        assert(empty());
        entropy_failure = false;
        invalid_clock   = false;
    }
    // A disconnect before certificate exchange is not a certificate rejection.
    XTlsHandle dropped = tls_start(ports[6]);
    uint32_t   dropped_events;
    assert(xapi_TlsWait(dropped, XTLS_EVENT_READY, &blocking, &dropped_events) == 1);
    auto dropped_info = tls_info(dropped);
    assert((dropped_events & XTLS_ERROR) && dropped_info.result != -EACCES && !dropped_info.verify_flags);
    assert(!xapi_TlsClose(dropped));
    assert(empty());
    // Retrying an EAGAIN write uses the SDK-owned plaintext, not the first pointer.
    XTlsHandle h = tls_start(ports[0]);
    ready(h);
    std::string request = "GET /binary HTTP/1.1\r\nHost: localhost\r\n\r\n", retry = request;
    block_send = true;
    assert(xapi_TlsSend(h, request.data(), request.size(), nullptr) == -EAGAIN);
    request[0] = 'X';
    assert(xapi_TlsSend(h, request.data(), request.size(), nullptr) == -EBUSY);
    block_send = false;
    send_all(h, retry);
    assert(tls_read(h).size() > payload.size());
    assert(!xapi_TlsClose(h));
    assert(empty());
    // A read timeout leaves the stream usable; a raw TCP FIN is TLS truncation.
    h = tls_start(ports[0]);
    ready(h);
    send_all(h, "GET /slow HTTP/1.1\r\nHost: localhost\r\n\r\n");
    XNetIoOptions short_io = {sizeof(short_io), 1, 5, 0, 0};
    assert(xapi_TlsReceive(h, bytes, sizeof(bytes), &short_io) == -ETIMEDOUT);
    assert(tls_info(h).state == XTLS_READY);
    assert(!tls_read(h).empty());
    assert(!xapi_TlsClose(h));
    h = tls_start(ports[0]);
    ready(h);
    send_all(h, "GET /raw-close HTTP/1.1\r\nHost: localhost\r\n\r\n");
    XNetResult last;
    assert(!tls_read(h, &last).empty() && last == -EPROTO);
    assert(!xapi_TlsClose(h));
    assert(empty());
    // Close from another thread safely wakes a blocked operation and revokes its handle.
    h = tls_start(ports[0]);
    ready(h);
    send_all(h, "GET /slow HTTP/1.1\r\nHost: localhost\r\n\r\n");
    unsigned                before = receiving;
    std::atomic<XNetResult> reader(1);
    std::thread             thread([&] {
        char b;
        reader = xapi_TlsReceive(h, &b, 1, &blocking);
    });
    while (receiving == before)
        std::this_thread::yield();
    assert(xapi_TlsReceive(h, bytes, 1, nullptr) == -EBUSY);
    assert(!xapi_TlsClose(h));
    thread.join();
    assert(reader == XNET_CANCELLED);
    assert(empty());
    // HTTP uses the same verified TLS engine and streams fragmented binary bodies.
    for (const char *path : {"/binary", "/chunked", "/redirect"})
    {
        XHttpHandle http = http_start(path, ports[0]);
        assert(http_read(http) == payload);
        XTlsPeerInfo info = {};
        info.size         = sizeof(info);
        info.version      = 1;
        assert(!xapi_HttpGetTlsInfo(http, &info) && info.state == XTLS_READY && !info.verify_flags);
        assert(!xapi_HttpClose(http));
        assert(empty());
    }
    for (int i : {0, 5})
    {
        std::string binary("post\0body\xff", 10);
        XHttpHandle http = http_start("/echo", ports[i], i == 0, binary);
        assert(http_read(http) == binary);
        assert(!xapi_HttpClose(http));
        assert(empty());
    }
    for (const char *path : {"/raw-close", "/truncated"})
    {
        XHttpHandle http = http_start(path, ports[0]);
        http_read(http, &last);
        assert(last == -EPROTO);
        assert(!xapi_HttpClose(http));
        assert(empty());
    }
    XHttpHandle http = http_start("/binary", ports[2]);
    assert(http_read(http, &last).empty() && last == -EACCES);
    XTlsPeerInfo bad = {};
    bad.size         = sizeof(bad);
    bad.version      = 1;
    assert(!xapi_HttpGetTlsInfo(http, &bad) && (bad.verify_flags & XTLS_CERT_EXPIRED));
    assert(!xapi_HttpClose(http));
    assert(empty());
    // Multiple sessions exercise the real PSA global key-slot mutexes.
    std::vector<std::thread> clients;
    for (unsigned i = 0; i < 4; ++i)
        clients.emplace_back([&] {
            for (unsigned j = 0; j < 2; ++j)
            {
                auto c = http_start("/chunked", ports[0]);
                assert(http_read(c) == payload);
                assert(!xapi_HttpClose(c));
            }
        });
    for (auto &client : clients)
        client.join();
    assert(empty());

    // Real verified TLS persists across requests, including Close of an older
    // completed request after the connection has been borrowed by a new one.
    for (int port : {ports[0], ports[1], ports[5]})
    {
        bool secure = port != ports[5];
        unsigned opened = socket_opens;
        auto first = http_start("/keepalive", port, secure, "", XHTTP_REUSE_CONNECTION);
        assert(http_read(first) == payload);
        auto second = http_start("/keepalive/chunked", port, secure, "", XHTTP_REUSE_CONNECTION);
        assert(!xapi_HttpClose(first));
        assert(http_read(second) == payload);
        assert(!xapi_HttpClose(second));
        auto third = http_start("/keepalive", port, secure, "", XHTTP_REUSE_CONNECTION);
        assert(http_read(third) == payload);
        assert(!xapi_HttpClose(third));
        assert(socket_opens == opened + 1);
        assert(!xapi_HttpCloseIdleConnections() && empty());
    }

    unsigned pool_opened = socket_opens;
    clients.clear();
    for (unsigned i = 0; i < 4; ++i)
        clients.emplace_back([&] {
            for (unsigned j = 0; j < 2; ++j)
            {
                auto request = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION);
                assert(http_read(request) == payload && !xapi_HttpClose(request));
            }
        });
    for (auto &client : clients) client.join();
    assert(socket_opens <= pool_opened + 4);
    assert(!xapi_HttpCloseIdleConnections() && empty());

    // A different explicit CA input cannot borrow a connection verified under
    // an earlier input, even when both valid bundles contain the same root.
    unsigned opened = socket_opens;
    http = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION);
    assert(http_read(http) == payload && !xapi_HttpClose(http));
    const std::string changed_ca = trust + "\n";
    http = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION, nullptr, &changed_ca);
    assert(http_read(http) == payload && !xapi_HttpClose(http));
    assert(socket_opens == opened + 2);
    assert(!xapi_HttpCloseIdleConnections() && empty());

    // File-backed trust is re-opened before reuse, checking both current bytes
    // and current access. A denial becomes a normal trust failure on reconnect.
    const std::string ca_copy = std::string(argv[1]) + ".pool-copy";
    write_trust(ca_copy, trust);
    opened = socket_opens;
    http = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION, ca_copy.c_str());
    assert(http_read(http) == payload && !xapi_HttpClose(http));
    write_trust(ca_copy, changed_ca);
    http = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION, ca_copy.c_str());
    assert(http_read(http) == payload && !xapi_HttpClose(http));
    assert(socket_opens == opened + 2);
    blocked_ca_path = ca_copy;
    http = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION, ca_copy.c_str());
    assert(http_read(http, &last).empty() && last == -EACCES);
    bad = {}; bad.size = sizeof(bad); bad.version = 1;
    assert(!xapi_HttpGetTlsInfo(http, &bad) && bad.failure == XTLS_FAILURE_TRUST);
    assert(!xapi_HttpClose(http));
    blocked_ca_path.clear();
    assert(!xapi_HttpCloseIdleConnections() && empty());

    // Default CA lookup must preserve its actual selected path and stop at a
    // new denial on an earlier path instead of bypassing it with a fallback.
    mapped_default_ca = ca_copy;
    default_ca_mode = 2; // First path absent; second path is the selected bundle.
    opened = socket_opens;
    http = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION, nullptr, nullptr, true);
    assert(http_read(http) == payload && !xapi_HttpClose(http));
    http = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION, nullptr, nullptr, true);
    assert(http_read(http) == payload && !xapi_HttpClose(http));
    assert(socket_opens == opened + 1);
    default_ca_mode = 1; // First path becomes present with the same bytes.
    http = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION, nullptr, nullptr, true);
    assert(http_read(http) == payload && !xapi_HttpClose(http));
    assert(socket_opens == opened + 2); // Different selected path forces new verification.
    default_ca_mode = 3; // A valid fallback exists, but the first path is denied.
    http = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION, nullptr, nullptr, true);
    assert(http_read(http, &last).empty() && last == -EACCES);
    assert(!xapi_HttpClose(http));
    mapped_default_ca.clear();
    assert(!xapi_HttpCloseIdleConnections() && empty());
    assert(!std::remove(ca_copy.c_str()));

    // Closing a peer and cancelling an incomplete response never leaves a
    // reusable connection. A TLS truncation still fails closed.
    for (const char *path : {"/keepalive/close", "/keepalive/truncated"})
    {
        http = http_start(path, ports[0], true, "", XHTTP_REUSE_CONNECTION);
        auto received = http_read(http, &last);
        if (std::strstr(path, "truncated")) assert(last == -EPROTO);
        else assert(last == 0 && received == payload);
        assert(!xapi_HttpClose(http) && empty());
    }
    http = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION);
    assert(xapi_HttpRead(http, bytes, 1, &blocking) == 1);
    assert(!xapi_HttpCancel(http));
    assert(xapi_HttpRead(http, bytes, 1, &blocking) == XNET_CANCELLED);
    assert(!xapi_HttpClose(http) && empty());

    // A request-owned cancel token must wake a blocking pooled TLS read while
    // the connection itself has an independent lifetime.
    http = http_start("/keepalive", ports[0], true, "", XHTTP_REUSE_CONNECTION);
    assert(http_read(http) == payload && !xapi_HttpClose(http));
    http = http_start("/keepalive/slow", ports[0], true, "", XHTTP_REUSE_CONNECTION);
    before = receiving;
    reader = 1;
    std::thread pooled_reader([&] { char b; reader = xapi_HttpRead(http, &b, 1, &blocking); });
    while (receiving == before) std::this_thread::yield();
    assert(!xapi_HttpCancel(http));
    pooled_reader.join();
    assert(reader == XNET_CANCELLED);
    assert(!xapi_HttpClose(http));
    assert(!xapi_HttpCloseIdleConnections() && empty());
    // A legitimate pre-epoch notBefore must not be confused with a parse error.
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    crt.valid_from       = {1960, 1, 1, 0, 0, 0};
    crt.valid_to         = {2099, 12, 31, 0, 0, 0};
    uint32_t flags       = MBEDTLS_X509_BADCERT_CN_MISMATCH;
    int      clock_error = 0;
    assert(!xapi_tls_verify_time(&clock_error, &crt, 0, &flags));
    assert(flags == MBEDTLS_X509_BADCERT_CN_MISMATCH && !clock_error);
    if (ipv6) assert(alternate_queries >= 10);
    std::puts("TLS 1.2/1.3, certificate rejection, entropy, time, truncation, concurrency and HTTP: PASS");
}
