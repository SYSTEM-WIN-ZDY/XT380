// SPDX-License-Identifier: Apache-2.0
// Reuse the scripted native transport, while exercising the production pool.
#define main xhttp_baseline_main
#include "xhttp_harness.cpp"
#undef main

static uint64_t pool_clock = 1000;
static XNetIoOptions blocking = {sizeof(blocking), 1, 100, 0, 0};
extern "C" int __real_clock_gettime(clockid_t, struct timespec *);
extern "C" int __wrap_clock_gettime(clockid_t clock, struct timespec *out)
{
    if (clock != CLOCK_MONOTONIC) return __real_clock_gettime(clock, out);
    out->tv_sec = time_t(pool_clock / 1000);
    out->tv_nsec = long((pool_clock % 1000) * 1000000);
    return 0;
}

static XHttpHandle pooled(const char *url = "http://a.test/", const char *method = "GET",
                          uint32_t flags = XHTTP_REUSE_CONNECTION, uint64_t limit = 0)
{
    XHttpRequestDesc desc = {};
    desc.size = sizeof(desc);
    desc.version = 1;
    desc.url = url;
    desc.method = method;
    desc.flags = flags;
    desc.max_response_bytes = limit;
    desc.total_timeout_ms = 1000;
    XHttpHandle handle;
    assert(!xapi_HttpRequestStart(&desc, &handle));
    return handle;
}

static void persistent(std::initializer_list<std::string> response)
{
    fixture(response);
    peer_stays_open = reuse_scripted = true;
}

static void consume(XHttpHandle handle, const char *expected)
{
    XNetResult last;
    std::string body = read_all(handle, &last);
    if (last || body != expected)
        std::fprintf(stderr, "pool consume failed: opens=%u replies=%zu expected=%s body=%s result=%lld\n",
                     socket_opens, requests.size(), expected, body.c_str(), static_cast<long long>(last));
    assert(last == 0 && body == expected);
    assert(!xapi_HttpClose(handle));
}

int main()
{
    persistent({response("one"), response("two")});
    auto first = pooled();
    assert(read_all(first) == "one");
    auto second = pooled("http://a.test/next");
    // Closing a completed request must not signal the borrowed connection.
    assert(!xapi_HttpClose(first));
    consume(second, "two");
    assert(socket_opens == 1 && requests.size() == 2 && objects.size() == 1);
    assert(requests[0].find("Connection: keep-alive\r\n") != std::string::npos);

    persistent({response("one"), response("two")});
    consume(pooled("https://a.test/"), "one");
    consume(pooled("https://a.test/next"), "two");
    assert(socket_opens == 1 && objects.size() == 1);

    persistent({"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\none\r\n0\r\nX-End: yes\r\n\r\n",
                response("two")});
    consume(pooled(), "one");
    consume(pooled(), "two");
    assert(socket_opens == 1);

    persistent({response("one"), response("two")});
    consume(pooled("http://a.test/", "GET", 0), "one");
    consume(pooled("http://a.test/", "GET", 0), "two");
    assert(socket_opens == 2 && objects.empty());
    assert(requests[0].find("Connection: close\r\n") != std::string::npos);

    // Origin includes scheme, host and port. HTTP/HTTPS never share a stream.
    for (const char *other : {"http://b.test/", "http://a.test:81/", "https://a.test/"})
    {
        persistent({response("one"), response("two")});
        consume(pooled(), "one");
        consume(pooled(other), "two");
        assert(socket_opens == 2);
    }

    for (const char *closed : {"HTTP/1.1 200 OK\r\nConnection: keep-alive, ClOsE\r\nContent-Length: 3\r\n\r\none",
                               "HTTP/1.1 200 OK\r\nConnection: keep-alive; close\r\nContent-Length: 3\r\n\r\none",
                               "HTTP/1.0 200 OK\r\nContent-Length: 3\r\n\r\none"})
    {
        persistent({closed, response("two")});
        consume(pooled(), "one");
        consume(pooled(), "two");
        assert(socket_opens == 2);
    }

    for (const char *bodyless : {"HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n",
                                 "HTTP/1.1 304 Not Modified\r\nContent-Length: 123\r\n\r\n"})
    {
        persistent({bodyless, response("two")});
        consume(pooled(), "");
        consume(pooled(), "two");
        assert(socket_opens == 1);
    }
    persistent({"HTTP/1.1 200 OK\r\nContent-Length: 123\r\n\r\n", response("two")});
    consume(pooled("http://a.test/", "HEAD"), "");
    consume(pooled(), "two");
    assert(socket_opens == 1);

    persistent({response("one"), response("two")});
    consume(pooled(), "one");
    pool_clock += 15001;
    consume(pooled(), "two");
    assert(socket_opens == 2);

    persistent({response("one"), response("two")});
    consume(pooled(), "one");
    // An already invalid idle handle is rejected before any new request bytes.
    objects.clear();
    consume(pooled(), "two");
    assert(socket_opens == 2 && requests.size() == 2);

    persistent({response("abc"), response("fresh")});
    auto handle = pooled();
    char byte;
    assert(xapi_HttpRead(handle, &byte, 1, &blocking) == 1);
    assert(!xapi_HttpCancel(handle));
    assert(xapi_HttpRead(handle, &byte, 1, &blocking) == XNET_CANCELLED);
    assert(!xapi_HttpClose(handle) && objects.empty());
    consume(pooled(), "fresh");
    assert(socket_opens == 2);

    persistent({response("abc"), response("fresh")});
    handle = pooled();
    assert(xapi_HttpRead(handle, &byte, 1, &blocking) == 1);
    assert(!xapi_HttpClose(handle) && objects.empty());
    consume(pooled(), "fresh");
    assert(socket_opens == 2);

    for (const std::string &bad : {std::string("HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nshort"),
         std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\nContent-Length: 3\r\n\r\n")})
    {
        fixture({bad});
        handle = pooled();
        XNetResult last;
        read_all(handle, &last);
        assert(last == -EPROTO);
        end(handle);
    }

    persistent({"HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nAB", response("fresh")});
    fragment = 8192;
    consume(pooled(), "A");
    consume(pooled(), "fresh");
    assert(socket_opens == 2); // Extra bytes cannot become the next response.

    fixture({response("late")});
    handle = pooled();
    stalled = true;
    wait_hook = [] { pool_clock += 2000; };
    XNetResult last;
    read_all(handle, &last);
    assert(last == -ETIMEDOUT);
    end(handle);

    persistent({response("0"), response("1"), response("2"), response("3"), response("4")});
    for (unsigned i = 0; i < 5; ++i)
    {
        ++pool_clock;
        std::string url = "http://a.test:" + std::to_string(80 + i) + "/";
        consume(pooled(url.c_str()), std::to_string(i).c_str());
    }
    assert(socket_opens == 5 && objects.size() == 4);
    assert(!xapi_HttpCloseIdleConnections() && objects.empty());

    XHttpRequestDesc invalid = {};
    invalid.size = sizeof(invalid); invalid.version = 1; invalid.url = "http://a.test/";
    invalid.flags = 2;
    assert(xapi_HttpRequestStart(&invalid, &handle) == -EINVAL);
    pid = 124;
    assert(xapi_HttpCloseIdleConnections() == -ECHILD);
    pid = 123;
    std::puts("Opt-in HTTP pool framing, lifecycle, isolation, stale/TTL, cancellation and bounds: PASS");
}
