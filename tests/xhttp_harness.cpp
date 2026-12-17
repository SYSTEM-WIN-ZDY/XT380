// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <net/xnet_address.h>
#include <string>
#include <thread>
#include <vector>
#include <xhttp.h>
#include <xnet_dns.h>

struct Connection
{
    unsigned kind;
    size_t   reply, cursor;
    bool     signaled;
};
static std::map<uint64_t, Connection> objects;
static std::vector<std::string>       replies, requests;
static size_t                         next_reply;
static uint64_t                       next_handle = 100, pid = 123;
static bool                           stalled;
static bool                           peer_stays_open, reuse_scripted;
static unsigned                       socket_opens;
static unsigned                       fragment = 3;
static void (*wait_hook)();
static XHttpHandle active;

extern "C" uint64_t enter_syscall(uint64_t nr, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
    if (nr == 39) return pid;
    if (nr == 24 || nr == 7430)
    {
        std::this_thread::yield();
        return 0;
    }
    return uint64_t(-ENOENT);
}
extern "C" XNetResult xapi_NetParseAddress(const char *text, XNetAddress *address)
{
    return xnet_address::parse(text, address);
}
extern "C" XNetResult xapi_NetCreateCancel(XNetHandle *out)
{
    *out          = ++next_handle;
    objects[*out] = {1, 0, 0, false};
    return 0;
}
extern "C" XNetResult xapi_NetSignalCancel(XNetHandle h)
{
    auto it = objects.find(h);
    if (it == objects.end() || it->second.kind != 1) return -EBADF;
    it->second.signaled = true;
    return 0;
}
extern "C" XNetResult xapi_NetClose(XNetHandle h)
{
    return objects.erase(h) ? 0 : -EBADF;
}
extern "C" XNetResult xapi_NetOpen(const XNetOpenDesc *, XNetHandle *out)
{
    assert(next_reply < replies.size());
    ++socket_opens;
    *out          = ++next_handle;
    objects[*out] = {2, next_reply++, 0, false};
    requests.push_back("");
    return 0;
}
extern "C" XNetResult xapi_NetConnect(XNetHandle, const XNetEndpoint *, const XNetIoOptions *)
{
    return 0;
}
extern "C" XNetResult xapi_NetQuery(XNetHandle, XNetSocketInfo *info)
{
    info->state             = XNET_CONNECTED;
    info->connection_result = 0;
    return 0;
}
extern "C" XNetResult xapi_NetResolveStart(const XNetResolveDesc *, XNetHandle *out)
{
    *out          = ++next_handle;
    objects[*out] = {3, 0, 0, false};
    return 0;
}
extern "C" XNetResult xapi_NetResolveGetResult(XNetHandle, XNetEndpoint *out, uint32_t, uint32_t *required)
{
    *out                = {};
    out->address.family = XNET_IPV4;
    *required           = 1;
    return 0;
}
extern "C" XNetResult xapi_NetSend(XNetHandle h, const void *data, uint64_t n, const XNetIoOptions *)
{
    auto it = objects.find(h);
    if (it == objects.end()) return -EBADF;
    if (stalled) return -EAGAIN;
    if (reuse_scripted && it->second.cursor == replies[it->second.reply].size() &&
        requests[it->second.reply].find("\r\n\r\n") != std::string::npos)
    {
        assert(next_reply < replies.size());
        it->second.reply = next_reply++;
        it->second.cursor = 0;
        requests.push_back("");
    }
    if (n > 7) n = 7;
    requests[it->second.reply].append(static_cast<const char *>(data), size_t(n));
    return XNetResult(n);
}
extern "C" XNetResult xapi_NetReceive(XNetHandle h, void *data, uint64_t n, const XNetIoOptions *)
{
    auto it = objects.find(h);
    if (it == objects.end()) return -EBADF;
    if (stalled) return -EAGAIN;
    Connection        &c     = it->second;
    const std::string &reply = replies[c.reply];
    size_t             bytes = reply.size() - c.cursor;
    if (!bytes && peer_stays_open) return -EAGAIN;
    if (bytes > fragment) bytes = fragment;
    if (bytes > n) bytes = size_t(n);
    std::memcpy(data, reply.data() + c.cursor, bytes);
    c.cursor += bytes;
    return XNetResult(bytes);
}
extern "C" XNetResult xapi_NetWaitMany(XNetWaitItem *items, uint32_t count, const XNetIoOptions *io)
{
    if (wait_hook)
    {
        auto hook = wait_hook;
        wait_hook = nullptr;
        hook();
    }
    if (io && io->cancel)
    {
        auto it = objects.find(io->cancel);
        if (it == objects.end() || it->second.kind != 1) return -EBADF;
        if (it->second.signaled) return XNET_CANCELLED;
    }
    unsigned ready = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        auto it = objects.find(items[i].object);
        if (it == objects.end())
            items[i].ready = XNET_INVALID;
        else if (it->second.kind == 1)
            items[i].ready = it->second.signaled ? XNET_DONE : 0;
        else if (it->second.kind == 3)
            items[i].ready = XNET_DONE;
        else
            items[i].ready = stalled ? 0 : items[i].events;
        ready += items[i].ready != 0;
    }
    if (!ready && io && io->timeout_ms) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return ready;
}
extern "C" XNetResult xapi_TlsConnectStart(const XTlsConnectDesc *, XTlsHandle *out)
{
    XNetOpenDesc desc = {};
    return xapi_NetOpen(&desc, out);
}
extern "C" XNetResult xapi_TlsWait(XTlsHandle, uint32_t mask, const XNetIoOptions *, uint32_t *events)
{
    *events = mask;
    return 1;
}
extern "C" XNetResult xapi_TlsGetPeerInfo(XTlsHandle, XTlsPeerInfo *info)
{
    info->state  = XTLS_READY;
    info->result = 0;
    return 0;
}
extern "C" XNetResult xapi_TlsSend(XTlsHandle h, const void *p, uint64_t n, const XNetIoOptions *io)
{
    return xapi_NetSend(h, p, n, io);
}
extern "C" XNetResult xapi_TlsReceive(XTlsHandle h, void *p, uint64_t n, const XNetIoOptions *io)
{
    return xapi_NetReceive(h, p, n, io);
}
extern "C" XNetResult xapi_TlsClose(XTlsHandle h)
{
    return xapi_NetClose(h);
}

namespace xnet_sdk {
int tls_http_enable_reuse(XTlsHandle) { return 0; }
bool tls_http_reuse_trust(XTlsHandle, const void *, uint32_t, const char *) { return true; }
}

static void fixture(std::initializer_list<std::string> response)
{
    assert(xapi_HttpCloseIdleConnections() == 0);
    assert(objects.empty());
    replies = response;
    requests.clear();
    next_reply = 0;
    stalled    = false;
    peer_stays_open = reuse_scripted = false;
    socket_opens = 0;
    fragment   = 3;
}
static XHttpHandle start(const char *url = "http://a.test/a/b", const char *method = "GET", uint32_t redirects = 0,
                         uint64_t limit = 0, const void *body = nullptr, uint64_t size = 0,
                         const XHttpHeader *headers = nullptr, uint32_t count = 0, int timeout = 1000)
{
    XHttpRequestDesc desc   = {};
    desc.size               = sizeof(desc);
    desc.version            = 1;
    desc.url                = url;
    desc.method             = method;
    desc.max_redirects      = redirects;
    desc.max_response_bytes = limit;
    desc.body               = body;
    desc.body_bytes         = size;
    desc.headers            = headers;
    desc.header_count       = count;
    desc.total_timeout_ms   = timeout;
    XHttpHandle h;
    assert(xapi_HttpRequestStart(&desc, &h) == 0);
    return h;
}
static std::string read_all(XHttpHandle h, XNetResult *last = nullptr)
{
    std::string   result;
    XNetIoOptions io = {sizeof(io), 1, 100, 0, 0};
    char          data[13];
    XNetResult    n;
    while ((n = xapi_HttpRead(h, data, sizeof(data), &io)) > 0)
        result.append(data, size_t(n));
    if (last)
        *last = n;
    else
        assert(n == 0);
    return result;
}
static XHttpResponseInfo info(XHttpHandle h)
{
    XHttpResponseInfo result = {};
    result.size              = sizeof(result);
    result.version           = 1;
    assert(!xapi_HttpGetResponseInfo(h, &result));
    return result;
}
static void end(XHttpHandle h)
{
    assert(xapi_HttpClose(h) == 0);
    assert(objects.empty());
}
static std::string response(const std::string &body)
{
    return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}
static void close_waiting()
{
    assert(xapi_HttpClose(active) == 0);
}
static void cancel_waiting()
{
    assert(xapi_HttpCancel(active) == 0);
}

int main()
{
    fixture({""});
    // Construct the binary response explicitly so embedded zeros are retained.
    replies[0] = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-Test: one\r\nx-test: two\r\n\r\n";
    replies[0].append("a\0bcd", 5);
    XHttpHandle   h      = start();
    XNetIoOptions io     = {sizeof(io), 1, 100, 0, 0};
    uint32_t      events = 0;
    assert(xapi_HttpWait(h, XHTTP_HEADERS_READY, &io, &events) == 1 && (events & XHTTP_HEADERS_READY));
    assert(xapi_HttpWait(h, XHTTP_DONE, &io, &events) == 0);
    assert(read_all(h) == std::string("a\0bcd", 5));
    assert(info(h).content_length == 5 && info(h).body_bytes == 5 && info(h).status_code == 200);
    char     header[16] = "unchanged";
    uint32_t required   = 0;
    assert(xapi_HttpGetHeader(h, "X-TEST", 1, nullptr, 0, &required) == 0 && required == 4);
    assert(xapi_HttpGetHeader(h, "x-test", 1, header, 2, &required) == -ENOBUFS && !std::strcmp(header, "unchanged"));
    assert(xapi_HttpGetHeader(h, "X-Test", 1, header, sizeof(header), &required) == 0 && !std::strcmp(header, "two"));
    assert(xapi_HttpGetHeader(h, "none", 0, header, sizeof(header), &required) == -ENOENT);
    end(h);

    fixture({"HTTP/1.1 103 Early Hints\r\nLink: </x>\r\n\r\nHTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
             "3;ext=value\r\nabc\r\n2\r\nde\r\n0\r\nX-Trailer: valid\r\n\r\n"});
    fragment = 1;
    h        = start();
    assert(read_all(h) == "abcde");
    assert(info(h).flags & XHTTP_CHUNKED);
    end(h);
    fixture({"HTTP/1.0 404 Missing\r\nX-H: a\r\n\r\nclose-delimited"});
    h = start();
    assert(read_all(h) == "close-delimited" && info(h).status_code == 404);
    end(h);
    fixture({"HTTP/1.1 200 OK\r\nContent-Length: 9999\r\n\r\n"});
    h = start("http://a.test/", "HEAD", 0, 1);
    assert(read_all(h).empty() && info(h).content_length == 9999);
    end(h);
    fixture({"HTTP/1.1 204 No Content\r\n\r\n"});
    h = start();
    assert(read_all(h).empty());
    end(h);

    for (const std::string bad :
         {"HTTP/1.1 200 OK\r\nContent-Length: 4\r\nContent-Length: 5\r\n\r\nabcde",
          "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
          "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\nabc", "HTTP/1.1 200 OK\r\n Folded: no\r\n\r\n",
          "HTTP/1.1 200 OK\nContent-Length: 0\n\n", "HTTP/1.1 200x OK\r\n\r\n", "HTTP/1.1 101 Switch\r\n\r\n",
          "HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nshort",
          "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n10000000000000000\r\n",
          "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nx0\r\n\r\n",
          "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nContent-Length: 4\r\n\r\n"})
    {
        fixture({bad});
        h = start();
        XNetResult result;
        read_all(h, &result);
        assert(result == -EPROTO && info(h).state == XHTTP_FAILED);
        end(h);
    }
    fixture({response("12345")});
    h = start("http://a.test/", "GET", 0, 4);
    XNetResult result;
    assert(read_all(h, &result).empty() && result == -EMSGSIZE);
    end(h);
    fixture({"HTTP/1.0 200 OK\r\n\r\n12345"});
    h = start("http://a.test/", "GET", 0, 4);
    assert(read_all(h, &result) == "1234" && result == -EMSGSIZE);
    end(h);
    fixture({"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\n12345\r\n0\r\n\r\n"});
    h = start("http://a.test/", "GET", 0, 4);
    assert(read_all(h, &result).empty() && result == -EMSGSIZE);
    end(h);

    XHttpHeader auth[] = {
        {"Authorization", "secret"       },
        {"Cookie",        "secret-cookie"},
        {"X-User",        "yes"          }
    };
    fixture({"HTTP/1.1 302 Found\r\nLocation: ../next?q=1\r\nContent-Length: 0\r\n\r\n", response("ok")});
    h = start("http://a.test/a/b", "POST", 3, 0, "binary\0body", 11, auth, 3);
    assert(read_all(h) == "ok");
    assert(requests[1].find("GET /next?q=1 HTTP/1.1") == 0 &&
           requests[1].find("Authorization: secret") != std::string::npos);
    assert(info(h).redirects == 1 && std::string(info(h).final_url) == "http://a.test/next?q=1");
    end(h);
    fixture({"HTTP/1.1 307 Again\r\nLocation: http://b.test:81/next\r\n\r\n", response("ok")});
    h = start("http://a.test/a/b", "POST", 3, 0, "a\0b", 3, auth, 3);
    assert(read_all(h) == "ok");
    assert(requests[1].find("POST /next HTTP/1.1") == 0 && requests[1].find("Authorization") == std::string::npos &&
           requests[1].find("Cookie:") == std::string::npos && requests[1].find("X-User: yes") != std::string::npos &&
           requests[1].substr(requests[1].size() - 3) == std::string("a\0b", 3));
    end(h);
    fixture({"HTTP/1.1 302 Found\r\nLocation: http://b.test/\r\n\r\n"});
    h = start("https://a.test/", "GET", 3);
    assert(read_all(h, &result).empty() && result == -EACCES);
    end(h);
    fixture({"HTTP/1.1 302 Found\r\nLocation: /loop\r\n\r\n", "HTTP/1.1 302 Found\r\nLocation: /loop\r\n\r\n"});
    h = start("http://a.test/", "GET", 1);
    assert(read_all(h, &result).empty() && result == -ELOOP);
    end(h);

    fixture({response("copy")});
    char        input[] = "original";
    char        value[] = "copied";
    XHttpHeader owned[] = {
        {"X-Copy", value}
    };
    h = start("http://a.test/", "POST", 0, 0, input, 8, owned, 1);
    std::memset(input, 'x', 8);
    std::memset(value, 'x', 6);
    assert(read_all(h) == "copy" && requests[0].find("X-Copy: copied") != std::string::npos &&
           requests[0].substr(requests[0].size() - 8) == "original");
    end(h);

    fixture({response("resume")});
    h                      = start();
    stalled                = true;
    XNetIoOptions short_io = {sizeof(short_io), 1, 3, 0, 0};
    char          bytes[8];
    assert(xapi_HttpRead(h, bytes, sizeof(bytes), &short_io) == -ETIMEDOUT && info(h).state != XHTTP_FAILED);
    stalled = false;
    assert(read_all(h) == "resume");
    end(h);
    fixture({response("never")});
    h       = start("http://a.test/", "GET", 0, 0, nullptr, 0, nullptr, 0, 3);
    stalled = true;
    assert(read_all(h, &result).empty() && result == -ETIMEDOUT && info(h).state == XHTTP_FAILED);
    end(h);
    fixture({response("closed")});
    active    = start();
    stalled   = true;
    wait_hook = close_waiting;
    assert(xapi_HttpRead(active, bytes, sizeof(bytes), &io) == XNET_CANCELLED && objects.empty());
    fixture({response("cancelled")});
    active    = start();
    stalled   = true;
    wait_hook = cancel_waiting;
    assert(xapi_HttpRead(active, bytes, sizeof(bytes), &io) == XNET_CANCELLED);
    end(active);

    XHttpRequestDesc invalid = {};
    invalid.size             = sizeof(invalid);
    invalid.version          = 1;
    XHttpHeader injected[]   = {
        {"X-Header", "yes\r\nInjected: no"}
    };
    invalid.url          = "http://a.test/";
    invalid.headers      = injected;
    invalid.header_count = 1;
    assert(xapi_HttpRequestStart(&invalid, &h) == -EINVAL);
    invalid.header_count = 0;
    for (const char *url : {"http://user:password@a.test/", "http://a.test:0/", "http://a.test:65536/",
                            "http://a.test/\r\nno", "http:///missing", "http://a.test\\evil/"})
    {
        invalid.url = url;
        assert(xapi_HttpRequestStart(&invalid, &h) < 0);
    }
    invalid.url    = "http://a.test/";
    invalid.method = "CONNECT";
    assert(xapi_HttpRequestStart(&invalid, &h) == -EOPNOTSUPP);
    invalid.method = nullptr;
    invalid.url    = "https://a.test/";
    assert(!xapi_HttpRequestStart(&invalid, &h));
    XTlsPeerInfo before = {};
    before.size         = sizeof(before);
    before.version      = 1;
    assert(xapi_HttpGetTlsInfo(h, &before) == -EINPROGRESS);
    end(h);
    pid = 124;
    assert(xapi_HttpRequestStart(&invalid, &h) == -ECHILD);
    pid = 123;
    assert(objects.empty());
    std::puts("HTTP framing, binary streaming, redirects, cancellation, timeout and lifetime: PASS");
    return 0;
}
