#include "../user/browser/browser_fetch.h"
#include "../user/browser/browser_download.h"
#include <fstream>
#include <xhttp.h>
#include <xnet_dns.h>
#include <xnet_manager.h>
#include <xnet_wifi.h>
#include <net/xnet_address.h>
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <time.h>
#include <vector>

namespace
{
struct Transport
{
    unsigned int kind;
    std::size_t reply = 0, cursor = 0;
    bool signaled = false, trusted = false;
    unsigned int tls_failure = 0;
};
std::map<uint64_t, Transport> objects;
std::vector<std::string> replies, requests, resolved_hosts;
std::vector<long long> receive_failures;
std::vector<bool> connection_stalls;
struct Arrival { uint64_t elapsed_ms; std::size_t available; };
std::vector<std::vector<Arrival>> receive_schedule;
std::size_t next_reply;
constexpr uint64_t CLOCK_START_MS = 1000;
uint64_t next_handle = 100, monotonic_ms = CLOCK_START_MS;
bool stalled, peer_stays_open, ca_granted, ca_denied;
unsigned int fragment = 3, tls_fail_mode, prompts, steps, tls_starts, cancellations;
long long tls_fail_code = -EACCES;

struct RetryTrace
{
    std::vector<BrowserRetryStatus> statuses;
    std::vector<uint64_t> times;
    bool running = true, cancel_waiting = false, cancel_second_attempt = false;
};

bool keep_retry_running(void *data)
{
    RetryTrace &trace = *static_cast<RetryTrace *>(data);
    return trace.running && !(trace.cancel_second_attempt && requests.size() >= 2);
}

void record_retry(const BrowserFetchResult &failed, const BrowserRetryStatus &status, void *data)
{
    RetryTrace &trace = *static_cast<RetryTrace *>(data);
    assert(!failed.ok && !failed.cancelled && failed.error_code == -ECONNRESET && failed.body.empty());
    assert(!failed.error_summary.empty() && failed.attempts + 1 == status.attempt);
    assert(objects.empty()); // A failed attempt releases every SDK handle before the countdown.
    trace.statuses.push_back(status);
    trace.times.push_back(monotonic_ms);
    if (trace.cancel_waiting && status.phase == BrowserRetryStatus::Phase::Waiting) trace.running = false;
}

BrowserFetchOptions retry_options(RetryTrace &trace)
{
    BrowserFetchOptions options;
    options.user_data = &trace;
    options.keep_running = keep_retry_running;
    options.retry_status = record_retry;
    return options;
}

bool transport_stalled(const Transport &transport)
{
    return stalled || (transport.reply < connection_stalls.size() && connection_stalls[transport.reply]);
}

uint64_t add(unsigned int kind)
{
    const uint64_t h = ++next_handle;
    objects[h] = Transport{kind};
    return h;
}
void fixture(std::initializer_list<std::string> response)
{
    assert(objects.empty());
    replies = response;
    requests.clear();
    resolved_hosts.clear();
    receive_failures.clear();
    connection_stalls.clear();
    receive_schedule.clear();
    next_reply = 0;
    stalled = peer_stays_open = ca_granted = ca_denied = false;
    tls_fail_mode = prompts = steps = tls_starts = cancellations = 0;
    tls_fail_code = -EACCES;
    monotonic_ms = CLOCK_START_MS;
    fragment = 3;
}
std::string response(const std::string &body)
{
    return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}
std::string ranged_response(const std::string &body, std::size_t begin, std::size_t end, const char *etag)
{
    return "HTTP/1.1 206 Partial Content\r\nContent-Length: " + std::to_string(end - begin) +
           "\r\nContent-Range: bytes " + std::to_string(begin) + "-" + std::to_string(end - 1) + "/" +
           std::to_string(body.size()) + "\r\nETag: " + etag + "\r\nConnection: close\r\n\r\n" +
           body.substr(begin, end - begin);
}
void attach(uint64_t h)
{
    assert(next_reply < replies.size());
    objects[h].reply = next_reply++;
    requests.emplace_back();
}
} // namespace

extern "C" int __real_clock_gettime(clockid_t clock, struct timespec *time);
extern "C" int __wrap_clock_gettime(clockid_t clock, struct timespec *time)
{
    if (clock != CLOCK_MONOTONIC) return __real_clock_gettime(clock, time);
    time->tv_sec = static_cast<time_t>(monotonic_ms / 1000);
    time->tv_nsec = static_cast<long>((monotonic_ms % 1000) * 1000000);
    return 0;
}

extern "C" uint64_t enter_syscall(uint64_t nr, uint64_t path, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
    if (nr == 39) return 123;
    if (nr == 24) return 0;
    if (nr == 2)
    {
        if (std::strcmp(reinterpret_cast<const char *>(path), "/etc/ssl/certs/ca-certificates.crt"))
            return uint64_t(-ENOENT);
        return ca_granted ? 42 : uint64_t(-EACCES);
    }
    if (nr == 3) return 0;
    return uint64_t(-ENOENT);
}
extern "C" int xj380_auto_file_access(const char *, uint64_t)
{
    ++prompts;
    if (ca_denied) return -1;
    ca_granted = true;
    return 0;
}
extern "C" void xapi_Sleep(unsigned long long ms)
{
    monotonic_ms += ms;
}
extern "C" void xapi_OutputSerial(char *) {}
extern "C" XNetResult xapi_NetGetCapabilities(XNetCapabilities *) { return -ENOSYS; }
extern "C" XNetResult xapi_NetEnumInterfaces(XNetInterfaceId *, uint32_t, uint32_t *) { return -ENOSYS; }
extern "C" XNetResult xapi_NetGetInterfaceInfo(XNetInterfaceId, XNetInterfaceInfo *) { return -ENOSYS; }
extern "C" XNetResult xapi_NetGetInterfaceAddresses(XNetInterfaceId, XNetInterfaceAddress *, uint32_t, uint32_t *)
{
    return -ENOSYS;
}
extern "C" XNetResult xapi_NetGetDnsConfig(XNetDnsConfig *) { return -ENOSYS; }
extern "C" XNetResult xapi_NetGetConfigStatus(XNetConfigStatus *) { return -ENOSYS; }
extern "C" XNetResult xapi_NetWifiGetStatus(XNetWifiStatus *) { return -ENOSYS; }
extern "C" XNetResult xapi_NetFormatAddress(const XNetAddress *, char *, uint32_t) { return -ENOSYS; }

extern "C" XNetResult xapi_NetParseAddress(const char *text, XNetAddress *address)
{
    return xnet_address::parse(text, address);
}
extern "C" XNetResult xapi_NetCreateCancel(XNetHandle *h)
{
    *h = add(1);
    return 0;
}
extern "C" XNetResult xapi_NetSignalCancel(XNetHandle h)
{
    assert(objects.count(h));
    ++cancellations;
    objects[h].signaled = true;
    return 0;
}
extern "C" XNetResult xapi_NetClose(XNetHandle h)
{
    assert(objects.erase(h));
    return 0;
}
extern "C" XNetResult xapi_NetOpen(const XNetOpenDesc *, XNetHandle *h)
{
    *h = add(2);
    attach(*h);
    return 0;
}
extern "C" XNetResult xapi_NetConnect(XNetHandle, const XNetEndpoint *, const XNetIoOptions *)
{
    return 0;
}
extern "C" XNetResult xapi_NetQuery(XNetHandle, XNetSocketInfo *info)
{
    info->state = XNET_CONNECTED;
    return 0;
}
extern "C" XNetResult xapi_NetResolveStart(const XNetResolveDesc *desc, XNetHandle *h)
{
    resolved_hosts.push_back(desc->hostname);
    *h = add(3);
    return 0;
}
extern "C" XNetResult xapi_NetResolveGetResult(XNetHandle, XNetEndpoint *out, uint32_t, uint32_t *required)
{
    *out = {};
    out->address.family = XNET_IPV4;
    *required = 1;
    return 0;
}
extern "C" XNetResult xapi_NetSend(XNetHandle h, const void *data, uint64_t bytes, const XNetIoOptions *)
{
    if (transport_stalled(objects.at(h))) return -EAGAIN;
    if (bytes > 7) bytes = 7;
    requests[objects.at(h).reply].append(static_cast<const char *>(data), std::size_t(bytes));
    return XNetResult(bytes);
}
extern "C" XNetResult xapi_NetReceive(XNetHandle h, void *data, uint64_t capacity, const XNetIoOptions *)
{
    Transport &t = objects.at(h);
    if (transport_stalled(t)) return -EAGAIN;
    if (t.reply < receive_schedule.size() && t.cursor < replies[t.reply].size())
    {
        std::size_t available = 0;
        for (const auto &arrival : receive_schedule[t.reply])
        {
            if (monotonic_ms - CLOCK_START_MS < arrival.elapsed_ms) break;
            available = arrival.available;
        }
        assert(available <= replies[t.reply].size());
        if (t.cursor >= available) return -EAGAIN;
        if (capacity > available - t.cursor) capacity = available - t.cursor;
    }
    std::size_t bytes = replies[t.reply].size() - t.cursor;
    if (!bytes && t.reply < receive_failures.size() && receive_failures[t.reply])
        return receive_failures[t.reply];
    if (!bytes && peer_stays_open) return -EAGAIN;
    if (bytes > capacity) bytes = std::size_t(capacity);
    if (bytes > fragment) bytes = fragment;
    std::memcpy(data, replies[t.reply].data() + t.cursor, bytes);
    t.cursor += bytes;
    return XNetResult(bytes);
}
extern "C" XNetResult xapi_NetWaitMany(XNetWaitItem *items, uint32_t count, const XNetIoOptions *io)
{
    ++steps;
    if (io && io->cancel && objects.at(io->cancel).signaled) return XNET_CANCELLED;
    unsigned int ready = 0;
    for (unsigned int i = 0; i < count; ++i)
    {
        Transport &t = objects.at(items[i].object);
        items[i].ready = t.kind == 1 ? (t.signaled ? XNET_DONE : 0)
                          : t.kind == 3 ? XNET_DONE : transport_stalled(t) ? 0 : items[i].events;
        ready += items[i].ready != 0;
    }
    if (!ready && io && io->timeout_ms > 0) monotonic_ms += static_cast<unsigned>(io->timeout_ms);
    return ready;
}
extern "C" XNetResult xapi_TlsConnectStart(const XTlsConnectDesc *desc, XTlsHandle *h)
{
    ++tls_starts;
    *h = add(4);
    objects[*h].trusted = desc->ca_file != nullptr;
    objects[*h].tls_failure = tls_fail_mode == 2 ? XTLS_FAILURE_VERIFY
                                    : tls_fail_mode == 3 ? XTLS_FAILURE_PROTOCOL
                                    : tls_fail_mode && !desc->ca_file ? XTLS_FAILURE_TRUST : 0;
    if (!objects[*h].tls_failure) attach(*h);
    return 0;
}
extern "C" XNetResult xapi_TlsWait(XTlsHandle h, uint32_t mask, const XNetIoOptions *, uint32_t *events)
{
    *events = objects.at(h).tls_failure ? XTLS_ERROR : mask;
    return 1;
}
extern "C" XNetResult xapi_TlsGetPeerInfo(XTlsHandle h, XTlsPeerInfo *info)
{
    info->failure = objects.at(h).tls_failure;
    info->state = info->failure ? XTLS_FAILED : XTLS_READY;
    info->result = info->failure ? tls_fail_code : 0;
    info->verify_flags = info->failure == XTLS_FAILURE_VERIFY ? XTLS_CERT_NAME : 0;
    info->backend_error = info->failure == XTLS_FAILURE_VERIFY ? -0x2700
                          : info->failure == XTLS_FAILURE_PROTOCOL ? -0x7200 : 0;
    return 0;
}
extern "C" XNetResult xapi_TlsSend(XTlsHandle h, const void *data, uint64_t bytes, const XNetIoOptions *io)
{
    return xapi_NetSend(h, data, bytes, io);
}
extern "C" XNetResult xapi_TlsReceive(XTlsHandle h, void *data, uint64_t bytes, const XNetIoOptions *io)
{
    return xapi_NetReceive(h, data, bytes, io);
}
extern "C" XNetResult xapi_TlsClose(XTlsHandle h)
{
    return xapi_NetClose(h);
}

namespace xnet_sdk {
int tls_http_enable_reuse(XTlsHandle) { return 0; }
bool tls_http_reuse_trust(XTlsHandle, const void *, uint32_t, const char *) { return true; }
}

static void test_downloads()
{
    using namespace browser_download;
    assert(disposition("ATTACHMENT; filename=\"../a;b.txt\"").name == "a;b.txt");
    assert(disposition("attachment; filename=ok; filename*=UTF-8''%ff").name == "ok");
    assert(url_filename("https://a.test/a%20b.zip?name=bad#x") == "a b.zip");
    assert(url_filename("https://a.test?x=/bad").empty());
    assert(filename("../..").empty() && filename("C:\\test\\ab:*?.  ") == "ab___");
    assert(filename("a\xe2\x80\xaegnp.exe") == "a_gnp.exe");
    assert(filename(std::string("file\0name", 9)).empty());

    char directory[] = "/tmp/xmuon-download-XXXXXX";
    assert(mkdtemp(directory));
    const auto root = std::string(directory) + "/Downloads";
    const auto target = root + "/测试.bin";
    auto read_file = [](const std::string &path) {
        std::ifstream input(path, std::ios::binary);
        assert(input);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    BrowserFetchOptions options;
    options.top_level_navigation = true;
    options.max_response_bytes = 16;
    auto configure = [&](BrowserDownload &file) {
        options.download = &file;
        file.directory = root;
        file.confirm = [](const std::string &, unsigned long long, void *) { return true; };
    };
    const std::string attachment =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Disposition: attachment; filename=fallback;"
        " filename*=UTF-8'zh'%2E%2E%2F%E6%B5%8B%E8%AF%95.bin\r\n";
    const std::string binary = std::string("a\0b", 3) + std::string(9 * 1024 * 1024, '\xff');
    const auto reply = attachment + "Content-Length: " + std::to_string(binary.size()) + "\r\n\r\n" + binary;
    {
        BrowserDownload file;
        configure(file);
        fixture({"HTTP/1.1 302 Found\r\nLocation: /new\r\nContent-Length: 0\r\n\r\n", reply});
        fragment = 16384;
        const auto result = browser_fetch_url("https://a.test/start", options);
        assert(result.ok && result.body.empty() && file.path == target && read_file(target) == binary);
        assert(file.bytes == binary.size() && file.total == binary.size() && requests.size() == 2);
    }
    {
        BrowserDownload file;
        configure(file);
        fixture({attachment + "Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n"});
        const auto result = browser_fetch_url("https://a.test/chunks", options);
        assert(result.ok && file.path == root + "/测试 (1).bin" && file.total == 0);
        assert(read_file(file.path) == "abc" && read_file(target) == binary);
        assert(unlink(file.path.c_str()) == 0);
    }
    {
        BrowserDownload file;
        configure(file);
        file.forced = true;
        file.suggested = "../empty.txt";
        fixture({response("")});
        const auto result = browser_fetch_url("http://a.test/", options);
        assert(result.ok && file.path == root + "/empty.txt" && read_file(file.path).empty());
        assert(unlink(file.path.c_str()) == 0);
    }
    {
        BrowserDownload file;
        configure(file);
        fixture({reply});
        fragment = 4096;
        BrowserFetchTask task("http://a.test/cancel", options);
        while (!file.bytes) assert(!task.poll());
        assert(file.bytes < binary.size() && task.result().body.empty());
        task.cancel();
        assert(task.result().cancelled && access(file.path.c_str(), F_OK) < 0 && objects.empty());
    }
    {
        BrowserDownload file;
        configure(file);
        fixture({attachment + "Content-Length: 12000\r\n\r\n" + std::string(9000, 'x')});
        fragment = 16384;
        const auto result = browser_fetch_url("http://a.test/truncated", options);
        assert(!result.ok && file.selected && !file.path.empty() && access(file.path.c_str(), F_OK) < 0);
        assert(requests.size() == 1 && read_file(target) == binary);
    }
    for (const auto &bad : {attachment + "Content-Length: 99\r\n\r\nshort",
                            attachment + "Content-Encoding: br\r\nContent-Length: 3\r\n\r\nabc",
                            attachment + "Content-Encoding: gzip\r\nContent-Length: 17\r\n\r\n12345678901234567"})
    {
        BrowserDownload file;
        configure(file);
        file.confirm = [](const std::string &, unsigned long long, void *) { assert(false); return false; };
        fixture({bad});
        const auto result = browser_fetch_url("https://a.test/bad", options);
        assert(!result.ok && file.selected && file.path.empty());
    }
    {
        BrowserDownload file;
        configure(file);
        fixture({response("too large for a page")});
        auto result = browser_fetch_url("http://a.test/page", options);
        assert(!file.selected && !result.ok && result.error_code == -EMSGSIZE);
        fixture({"HTTP/1.1 404 Not Found\r\nContent-Disposition: attachment\r\nContent-Length: 3\r\n\r\nbad"});
        result = browser_fetch_url("http://a.test/missing.zip", options);
        assert(!file.selected && result.status_code == 404 && result.body == "bad");
        options.top_level_navigation = false;
        fixture({attachment + "Content-Length: 3\r\n\r\nabc"});
        result = browser_fetch_url("http://a.test/image", options);
        assert(!file.selected && result.ok && result.body == "abc");
        options.top_level_navigation = true;
        file.confirm = [](const std::string &, unsigned long long, void *) { return false; };
        fixture({"HTTP/1.1 200 OK\r\nContent-Type: application/pdf\r\nContent-Length: 3\r\n\r\nabc"});
        result = browser_fetch_url("http://a.test/document", options);
        assert(result.cancelled && file.selected && file.path.empty());
    }
    assert(unlink(target.c_str()) == 0 && rmdir(root.c_str()) == 0 && rmdir(directory) == 0);
}

int main()
{
    test_downloads();
    fixture({response("ok")});
    peer_stays_open = true;
    auto result = browser_fetch_url("http://a.test:8080?q=one#private");
    assert(result.ok && result.body == "ok" && result.final_url == "http://a.test:8080/?q=one");
    assert(resolved_hosts[0] == "a.test");
    assert(requests[0].find("GET /?q=one HTTP/1.1\r\n") == 0);
    assert(requests[0].find("Host: a.test:8080\r\n") != std::string::npos);
    assert(requests[0].find("Connection: keep-alive\r\n") != std::string::npos);
    assert(objects.size() == 1); // Browser explicitly opted in; only the idle socket remains.
    assert(xapi_HttpCloseIdleConnections() == 0);
    assert(requests[0].find("private") == std::string::npos && objects.empty());

    BrowserFetchOptions no_retry;
    no_retry.max_retries = 0;
    const std::string slow_body(1024, 'a');
    const auto slow_reply = response(slow_body);
    const auto headers = slow_reply.size() - slow_body.size();
    fixture({slow_reply});
    receive_schedule = {{{0, headers}, {9000, headers + 256}, {18000, headers + 512},
                         {27000, headers + 768}, {36000, slow_reply.size()}}};
    result = browser_fetch_url("https://a.test/slow-image", no_retry);
    assert(result.ok && result.body == slow_body && monotonic_ms >= CLOCK_START_MS + 36000 && objects.empty());

    // A complete response header starts the body idle clock; a later body
    // fragment moves it again. Receiving part of the declared body is not success.
    fixture({slow_reply});
    receive_schedule = {{{18000, headers}, {34000, headers + 1}}};
    result = browser_fetch_url("http://a.test/stalled-body", no_retry);
    assert(!result.ok && result.error_code == -ETIMEDOUT && result.status_code == 200 && result.body.empty());
    assert(monotonic_ms >= CLOCK_START_MS + 54000 && monotonic_ms < CLOCK_START_MS + 54010 && objects.empty());

    // Mirror the 8260 trace: HTTP 200 stops after 1,015,808 bytes. A later
    // range also stalls; the following request must start at the new offset.
    std::string large_body(2361041, '\0');
    for (std::size_t i = 0; i < large_body.size(); ++i) large_body[i] = char((i ^ (i >> 13)) % 251);
    constexpr std::size_t first = 1015808, second = first + 44411, chunk = 256 * 1024;
    const std::string tagged_head = "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nContent-Length: " +
        std::to_string(large_body.size()) + "\r\nETag: \"known\"\r\nConnection: close\r\n\r\n";
    const auto tagged = tagged_head + large_body;
    const auto partial = ranged_response(large_body, first, first + chunk, "\"known\"");
    fixture({tagged, partial});
    for (std::size_t begin = second; begin < large_body.size(); begin += chunk)
        replies.push_back(ranged_response(large_body, begin, std::min(begin + chunk, large_body.size()), "\"known\""));
    receive_schedule = {{{0, tagged_head.size() + first}}, {{0, partial.size() - chunk + second - first}}};
    fragment = 16384;
    result = browser_fetch_url("https://a.test/stalled-image");
    assert(result.ok && result.status_code == 200 && result.content_type == "image/png" &&
           result.body == large_body && result.attempts == 3 && objects.empty());
    assert(requests.size() == replies.size() && requests[0].find("\r\nRange:") == std::string::npos);
    assert(requests[1].find("Range: bytes=1015808-1277951\r\n") != std::string::npos);
    assert(requests[2].find("Range: bytes=1060219-1322362\r\n") != std::string::npos);
    for (std::size_t i = 1; i < requests.size(); ++i)
        assert(requests[i].find("\r\nIf-Range: \"known\"\r\n") != std::string::npos);

    // Three stalls exhausted the old limit even as the image kept advancing.
    const auto third_range = ranged_response(large_body, second, second + chunk, "\"known\"");
    constexpr auto third = second + 229367;
    fixture({tagged, partial, third_range});
    for (std::size_t begin = third; begin < large_body.size(); begin += chunk)
        replies.push_back(ranged_response(large_body, begin, std::min(begin + chunk, large_body.size()), "\"known\""));
    receive_schedule = {{{0, tagged_head.size() + first}}, {{0, partial.size() - chunk + second - first}},
                        {{0, third_range.size() - chunk + third - second}}};
    fragment = 16384;
    result = browser_fetch_url("https://a.test/repeated-image-stall");
    assert(result.ok && result.body == large_body && result.attempts == 4 && objects.empty());
    assert(requests.size() == replies.size());
    assert(requests[3].find("\r\nRange: bytes=" + std::to_string(third) + "-") != std::string::npos);

    // Header and TLS traffic alone cannot extend the retry budget.
    fixture({tagged, partial, third_range});
    receive_schedule = {{{0, tagged_head.size() + first}}, {{0, partial.size() - chunk + second - first}},
                        {{0, third_range.size() - chunk}}};
    fragment = 16384;
    result = browser_fetch_url("https://a.test/no-range-progress");
    assert(!result.ok && result.error_code == -ETIMEDOUT && result.attempts == 3 && result.body.empty() &&
           requests.size() == 3 && objects.empty());

    // If the origin replaces the file, If-Range can return 200. Use that
    // complete representation without prepending the old bytes.
    fixture({tagged, response("replacement")});
    receive_schedule = {{{0, tagged_head.size() + first}}};
    fragment = 16384;
    result = browser_fetch_url("https://a.test/replaced-image");
    assert(result.ok && result.body == "replacement" && requests.size() == 2 && objects.empty());
    assert(requests[1].find("\r\nIf-Range: \"known\"\r\n") != std::string::npos);

    // A shifted Content-Range or a changed validator cannot be appended.
    for (const auto &bad : {ranged_response(large_body, first + 1, first + 1 + chunk, "\"known\""),
                            ranged_response(large_body, first, first + chunk, "\"different\"")})
    {
        fixture({tagged, bad, response("clean retry")});
        receive_schedule = {{{0, tagged_head.size() + first}}};
        fragment = 16384;
        result = browser_fetch_url("https://a.test/invalid-range");
        assert(result.ok && result.body == "clean retry" && requests.size() == 3 && objects.empty());
        assert(requests[2].find("\r\nRange:") == std::string::npos);
    }

    fixture({slow_reply});
    receive_schedule = {{{0, headers - 1}, {31000, slow_reply.size()}}};
    result = browser_fetch_url("http://a.test/stalled-headers", no_retry);
    assert(!result.ok && result.error_code == -ETIMEDOUT && result.body.empty() && objects.empty());
    assert(monotonic_ms == CLOCK_START_MS + 30000);

    // Regular progress cannot keep a single attempt alive beyond its total budget.
    fixture({slow_reply});
    receive_schedule.resize(1);
    for (unsigned tick = 0; tick <= 13; ++tick)
        receive_schedule[0].push_back({tick * 10000U, headers + tick + 1});
    result = browser_fetch_url("http://a.test/long-transfer", no_retry);
    assert(!result.ok && result.error_code == -ETIMEDOUT && result.status_code == 200 && objects.empty());
    assert(monotonic_ms == CLOCK_START_MS + 120000);

    const std::string slow_redirect = "HTTP/1.1 302 Found\r\nLocation: /next\r\n"
                                      "Connection: close\r\nContent-Length: 0\r\n\r\n";
    fixture({slow_redirect, slow_redirect, slow_redirect, slow_redirect, slow_reply});
    receive_schedule.resize(5);
    for (unsigned hop = 0; hop < 4; ++hop)
        receive_schedule[hop].push_back({25000U * (hop + 1), slow_redirect.size()});
    receive_schedule[4].push_back({125000, slow_reply.size()});
    result = browser_fetch_url("http://a.test/delayed-redirect", no_retry);
    assert(!result.ok && result.error_code == -ETIMEDOUT && requests.size() == 5 && objects.empty());
    assert(monotonic_ms == CLOCK_START_MS + 120000);

    for (const char *status : {"301", "302", "303", "307", "308"})
    {
        fixture({std::string("HTTP/1.1 ") + status + " Redirect\r\nLocation: ../new?q=2\r\nContent-Length: 0\r\n\r\n", response("new")});
        result = browser_fetch_url("https://a.test:8443/a/old");
        assert(result.ok && result.body == "new" && result.final_url == "https://a.test:8443/new?q=2");
        assert(requests.size() == 2 && requests[1].find("GET /new?q=2 HTTP/1.1") == 0 && objects.empty());
    }
    fixture({"HTTP/1.1 103 Early Hints\r\nLink: </style>\r\n\r\nHTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: Text/HTML; title=\"x;charset=bad\"; CHARSET=\"GBK\"; foo=bar\r\n\r\n3\r\nabc\r\n0\r\n\r\n"});
    result = browser_fetch_url("http://a.test/");
    assert(result.ok && result.body == "abc" && result.content_type == "text/html" && result.charset == "gbk");
    assert(objects.empty());

    for (const std::string &bad : {
         std::string("HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nshort"),
         std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n"),
         std::string("HTTP/1.1 200 OK\r\nContent-Length: 3\r\nContent-Length: 4\r\n\r\nabc"),
         std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 3\r\n\r\n")})
    {
        fixture({bad});
        result = browser_fetch_url("http://a.test/");
        assert(!result.ok && result.error_code == -EPROTO && result.body.empty() && objects.empty());
        assert(result.attempts == 1 && requests.size() == 1);
    }
    fixture({response("too big")});
    BrowserFetchOptions limit;
    limit.max_response_bytes = 3;
    result = browser_fetch_url("http://a.test/", limit);
    assert(!result.ok && result.error_code == -EMSGSIZE && result.body.empty() && objects.empty());

    // Independent Python gzip output: the server can send compressed content
    // despite Accept-Encoding: identity. Both wire and decoded sizes are bounded.
    static const char gzip_body[] =
        "\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\x03\x4b\xaf\xca\x2c\x50\x48"
        "\x49\x4d\xce\x4f\x49\x4d\x51\x28\x4a\x2d\x2e\xc8\xcf\x2b\x4e\x05"
        "\x00\x68\x71\x9c\xcf\x15\x00\x00\x00";
    const auto compressed_response = [](const char *body, std::size_t size) {
        return "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Type: text/plain; charset=utf-8\r\n"
               "Content-Length: " + std::to_string(size) + "\r\n\r\n" + std::string(body, size);
    };
    fixture({compressed_response(gzip_body, sizeof(gzip_body) - 1)});
    result = browser_fetch_url("http://a.test/gzip");
    assert(result.ok && result.body == "gzip decoded response" && result.charset == "utf-8" && objects.empty());

    static const char gzip_expansion[] =
        "\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\x03\x73\x74\x1c\x05\xa3\x60"
        "\x14\x8c\x54\x00\x00\x1a\xfb\x37\xb7\x00\x04\x00\x00";
    fixture({compressed_response(gzip_expansion, sizeof(gzip_expansion) - 1)});
    BrowserFetchOptions decoded_limit;
    decoded_limit.max_response_bytes = 128;
    result = browser_fetch_url("http://a.test/gzip-expansion", decoded_limit);
    assert(!result.ok && result.body.empty() && objects.empty());

    fixture({"HTTP/1.1 404 Not Found\r\nContent-Length: 7\r\n\r\nmissing"});
    result = browser_fetch_url("http://a.test/");
    assert(result.ok && result.status_code == 404 && result.body == "missing" && objects.empty());

    fixture({response(std::string("a\0b", 3))});
    result = browser_fetch_url(" a.test/path/中文 name ");
    assert(result.ok && result.body == std::string("a\0b", 3));
    assert(requests[0].find("GET /path/%E4%B8%AD%E6%96%87%20name HTTP/1.1") == 0 && objects.empty());
    for (const char *url : {"http://a.test:80junk/", "http://a.test:0/", "http://user@a.test/", "file:///x", "http://a.test/\r\nInjected:yes"})
    {
        fixture({});
        result = browser_fetch_url(url);
        assert(!result.ok && objects.empty() && requests.empty());
    }
    fixture({response("unused")});
    stalled = true;
    unsigned int callbacks = 0;
    BrowserFetchOptions cancel;
    cancel.user_data = &callbacks;
    cancel.keep_running = [](void *data) { return ++*static_cast<unsigned int *>(data) < 5; };
    result = browser_fetch_url("http://a.test/", cancel);
    assert(!result.ok && result.cancelled && result.body.empty() && callbacks == 5 && objects.empty());

    fixture({response("authorized")});
    tls_fail_mode = 1;
    result = browser_fetch_url("https://a.test/");
    assert(result.ok && result.body == "authorized" && prompts == 1 && objects.empty());
    fixture({});
    tls_fail_mode = 1;
    ca_denied = true;
    result = browser_fetch_url("https://a.test/");
    assert(!result.ok && result.error_code == -EACCES && prompts == 1 && objects.empty());
    const std::string to_https = "HTTP/1.1 302 Found\r\nLocation: https://a.test/secure\r\nContent-Length: 0\r\n\r\n";
    fixture({to_https, to_https, response("secure redirect")});
    tls_fail_mode = 1;
    result = browser_fetch_url("http://a.test/");
    assert(result.ok && result.body == "secure redirect" && result.final_url == "https://a.test/secure" &&
           prompts == 1 && objects.empty());
    fixture({});
    tls_fail_mode = 2;
    result = browser_fetch_url("https://a.test/");
    assert(!result.ok && result.error_code == -EACCES && !prompts && objects.empty());
    assert(result.tls_failure == XTLS_FAILURE_VERIFY && result.tls_backend_error == -0x2700 &&
           result.tls_verify_flags == XTLS_CERT_NAME && result.error.find("backend=-9984") != std::string::npos);

    // Restart the original GET after a partial response resets; bytes from the
    // failed attempt must not leak into the successful document.
    fixture({"HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\nstale", response("fresh")});
    receive_failures = {-ECONNRESET};
    RetryTrace recovered;
    result = browser_fetch_url("http://a.test/retry?q=original", retry_options(recovered));
    assert(result.ok && result.body == "fresh" && result.attempts == 2 && !result.error_code);
    assert(result.error.empty() && result.error_summary.empty() && requests.size() == 2 && objects.empty());
    assert(requests[0] == requests[1] && resolved_hosts.size() == 2);
    assert(recovered.statuses.size() == 3);
    for (std::size_t i = 0; i < recovered.statuses.size(); ++i)
    {
        const auto &status = recovered.statuses[i];
        assert(status.attempt == 2 && status.max_attempts == 3);
        assert(status.phase == (i == 2 ? BrowserRetryStatus::Phase::Starting : BrowserRetryStatus::Phase::Waiting));
        assert(status.remaining_ms == (i == 0 ? 2000U : i == 1 ? 1000U : 0U));
    }
    assert(recovered.times[1] - recovered.times[0] == 1000);
    assert(recovered.times[2] - recovered.times[0] == 2000);

    fixture({"", "", ""});
    receive_failures = {-ECONNRESET, -ECONNRESET, -ECONNRESET};
    RetryTrace exhausted;
    BrowserFetchOptions bounded = retry_options(exhausted);
    bounded.max_retries = 100; // The production cap still permits only three total attempts.
    result = browser_fetch_url("http://a.test/", bounded);
    assert(!result.ok && !result.cancelled && result.error_code == -ECONNRESET && result.attempts == 3);
    assert(result.body.empty() && !result.error_summary.empty() && requests.size() == 3 && objects.empty());
    assert(exhausted.statuses.size() == 9);
    unsigned int starting = 0;
    uint64_t first_wait = 0;
    for (std::size_t i = 0; i < exhausted.statuses.size(); ++i)
    {
        const auto &status = exhausted.statuses[i];
        assert(status.max_attempts == 3 && status.attempt == (i < 3 ? 2U : 3U));
        if (status.phase == BrowserRetryStatus::Phase::Starting)
        {
            ++starting;
            assert(!status.remaining_ms);
            assert(exhausted.times[i] - first_wait == (starting == 1 ? 2000U : 5000U));
        }
        else
        {
            if (i == 0 || i == 3) first_wait = exhausted.times[i];
            assert(status.remaining_ms == (i < 3 ? 2000U - static_cast<unsigned>(i) * 1000U
                                                 : 5000U - static_cast<unsigned>(i - 3) * 1000U));
        }
    }
    assert(starting == 2);

    fixture({""});
    receive_failures = {-ETIMEDOUT};
    result = browser_fetch_url("http://a.test/", no_retry);
    assert(!result.ok && result.error_code == -ETIMEDOUT && result.attempts == 1);
    assert(requests.size() == 1 && objects.empty());

    fixture({""});
    receive_failures = {-ECONNRESET};
    RetryTrace waiting_cancel;
    waiting_cancel.cancel_waiting = true;
    result = browser_fetch_url("http://a.test/", retry_options(waiting_cancel));
    assert(!result.ok && result.cancelled && result.error_code == -ECANCELED && result.attempts == 1);
    assert(result.body.empty() && requests.size() == 1 && objects.empty());
    assert(waiting_cancel.statuses.size() == 1 &&
           waiting_cancel.statuses[0].phase == BrowserRetryStatus::Phase::Waiting);

    fixture({"", response("unused")});
    receive_failures = {-ECONNRESET};
    connection_stalls = {false, true};
    RetryTrace active_cancel;
    active_cancel.cancel_second_attempt = true;
    result = browser_fetch_url("http://a.test/", retry_options(active_cancel));
    assert(!result.ok && result.cancelled && result.error_code == -ECANCELED && result.attempts == 2);
    assert(result.body.empty() && requests.size() == 2 && requests[1].empty() && objects.empty());
    assert(active_cancel.statuses.size() == 3 && cancellations > 0);

    // TLS classification takes priority even when its associated errno happens
    // to be transient. Verification diagnostics must survive the retry wrapper.
    for (unsigned int mode : {2U, 3U})
    {
        fixture({});
        tls_fail_mode = mode;
        tls_fail_code = -ECONNRESET;
        RetryTrace blocked_tls;
        result = browser_fetch_url("https://a.test/", retry_options(blocked_tls));
        assert(!result.ok && result.error_code == -ECONNRESET && result.attempts == 1);
        assert(result.tls_failure == (mode == 2 ? XTLS_FAILURE_VERIFY : XTLS_FAILURE_PROTOCOL));
        assert(result.tls_backend_error == (mode == 2 ? -0x2700 : -0x7200));
        assert(result.tls_verify_flags == (mode == 2 ? XTLS_CERT_NAME : 0U));
        assert(blocked_tls.statuses.empty() && tls_starts == 1 && !prompts && objects.empty());
    }

    fixture({"HTTP/1.1 302 Found\r\nLocation: http://a.test/insecure\r\nContent-Length: 0\r\n\r\n"});
    result = browser_fetch_url("https://a.test/");
    assert(!result.ok && result.error_code == -EACCES && !prompts && objects.empty());
    fixture({"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nCache-Control: max-age=300\r\nAge: 200\r\nVary: *\r\n\r\nok"});
    result = browser_fetch_url("http://cache.test/");
    assert(result.ok && result.cache_control == "max-age=300" && result.cache_age == 200 && result.cache_vary_star);
    xapi_HttpCloseIdleConnections();
    // Intermediate redirect headers establish the same session used by a
    // subsequent search/result navigation. Repeated Set-Cookie are independent.
    fixture({"HTTP/1.1 302 Found\r\nLocation: /search\r\nContent-Length: 0\r\n"
             "Set-Cookie: session=first; Path=/; Secure; HttpOnly\r\n"
             "Set-Cookie: preference=zh; Domain=.cookie.test; Path=/; Secure\r\n\r\n", response("results")});
    BrowserFetchOptions navigation;
    navigation.top_level_navigation = true;
    navigation.cookie_site = "https://www.cookie.test/";
    result = browser_fetch_url("https://www.cookie.test/start", navigation);
    assert(result.ok && result.final_url == "https://www.cookie.test/search" && requests.size() == 2);
    assert(requests[0].find("Cookie:") == std::string::npos);
    assert(requests[1].find("Cookie: session=first; preference=zh\r\n") != std::string::npos);
    assert(result.cache_control.find("no-store") != std::string::npos && objects.empty());

    fixture({"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
             "Set-Cookie: session=gone; Path=/; Secure; Max-Age=0\r\n\r\nok"});
    result = browser_fetch_url("https://www.cookie.test/delete", navigation);
    assert(result.ok && requests[0].find("session=first") != std::string::npos && objects.empty());
    fixture({response("next page")});
    result = browser_fetch_url("https://www.cookie.test/search?pn=10", navigation);
    assert(result.ok && requests[0].find("session=") == std::string::npos);
    assert(requests[0].find("Cookie: preference=zh\r\n") != std::string::npos && objects.empty());

    fixture({"HTTP/1.1 302 Found\r\nLocation: https://result.test/landing\r\nContent-Length: 0\r\n\r\n",
             response("linked result")});
    result = browser_fetch_url("https://www.cookie.test/link", navigation);
    assert(result.ok && requests[0].find("preference=zh") != std::string::npos);
    assert(requests[1].find("Cookie:") == std::string::npos && objects.empty());

    // A reset after valid response headers must not discard Set-Cookie. A
    // malformed header section must not publish cookies into the session.
    fixture({"HTTP/1.1 200 OK\r\nContent-Length: 20\r\n"
             "Set-Cookie: retained=yes; Path=/\r\n\r\nshort"});
    receive_failures = {-ECONNRESET};
    BrowserFetchOptions once;
    once.max_retries = 0;
    result = browser_fetch_url("http://failure-cookie.test/", once);
    assert(!result.ok && objects.empty());
    fixture({response("after reset")});
    result = browser_fetch_url("http://failure-cookie.test/", once);
    assert(result.ok && requests[0].find("Cookie: retained=yes\r\n") != std::string::npos && objects.empty());
    fixture({"HTTP/1.1 200 OK\r\nSet-Cookie: invalid=yes; Path=/\r\n"
             "Content-Length: 1\r\nContent-Length: 2\r\n\r\nx"});
    result = browser_fetch_url("http://invalid-cookie.test/", once);
    assert(!result.ok && objects.empty());
    fixture({response("after invalid headers")});
    result = browser_fetch_url("http://invalid-cookie.test/", once);
    assert(result.ok && requests[0].find("Cookie:") == std::string::npos && objects.empty());

    fixture({"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
             "Set-Cookie: strict=1; Path=/; SameSite=Strict; Secure\r\n"
             "Set-Cookie: lax=1; Path=/; Secure\r\n\r\nok"});
    result = browser_fetch_url("https://same-cookie.test/", navigation);
    assert(result.ok && objects.empty());
    fixture({response("cross-site resource")});
    BrowserFetchOptions subresource;
    subresource.cookie_site = "https://other.test/";
    result = browser_fetch_url("https://same-cookie.test/image", subresource);
    assert(result.ok && requests[0].find("Cookie:") == std::string::npos && objects.empty());
    fixture({response("cross-site navigation")});
    subresource.top_level_navigation = true;
    result = browser_fetch_url("https://same-cookie.test/page", subresource);
    assert(result.ok && requests[0].find("Cookie: lax=1\r\n") != std::string::npos && objects.empty());

    // A concurrent session change must not turn an older anonymous response
    // into a fresh entry in the new session's URL-only resource cache.
    fixture({"HTTP/1.1 200 OK\r\nContent-Length: 3\r\nCache-Control: max-age=300\r\n\r\nold",
             "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nSet-Cookie: session=new; Path=/\r\n\r\nnew"});
    connection_stalls = {true, false};
    BrowserFetchTask older("http://generation-cookie.test/before", once);
    assert(!older.poll());
    result = browser_fetch_url("http://generation-cookie.test/change", once);
    assert(result.ok && result.body == "new");
    connection_stalls[0] = false;
    while (!older.poll()) {}
    result = older.take_result();
    assert(result.ok && result.body == "old" && result.cache_control.find("no-store") != std::string::npos);
    assert(requests[0].find("Cookie:") == std::string::npos && objects.empty());

    fixture({"HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n",
             "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n",
             "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n",
             "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n",
             "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n",
             "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n",
             "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n",
             "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n",
             "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n"});
    result = browser_fetch_url("http://loop.test/", once);
    assert(!result.ok && result.error_code == -ELOOP && requests.size() == 9 && objects.empty());
    std::puts("Browser timeouts, cookies, redirects, framing, consent, bounded retries, cancellation and lifetime: PASS");
}
