// SPDX-License-Identifier: Apache-2.0
// Real user ELF, loaded into a disposable image by run_xhttp_qemu.py.
#include "xhttp_probe_config.h"
#include <errno.h>
#include <https_client.h>
#include <sys/wait.h>
#include <x3api.h>
#include <xhttp.h>
#include <xnet_manager.h>
#include <xnet_runtime.h>
#include "runtime_probe_report.h"

static unsigned      failures;
static XNetIoOptions blocking = {sizeof(blocking), 1, 30000, 0, 0};
static const char    binary[] = {'a', 0, 'b', char(255), 'z'};

static char     legacy_reply[512];
static unsigned legacy_bytes;

static int legacy_receive(const char *data, int bytes, void *)
{
    unsigned copy = unsigned(bytes);
    if (copy > sizeof(legacy_reply) - legacy_bytes) return -1;
    memcpy(legacy_reply + legacy_bytes, data, copy);
    legacy_bytes += copy;
    return 0;
}

static void check(const char *name, bool ok, XNetResult result = 0)
{
    char message[200];
    snprintf(message, sizeof(message), "XHTTP_RUNTIME %s %s result=%lld\n", ok ? "PASS" : "FAIL", name, result);
    xapi_OutputSerial(message);
    probe_report::append(message);
    if (!ok) ++failures;
    if (!ok) probe_report::save("/xhttp-result.txt");
}

static XTlsHandle tls_start(unsigned port, const char *name = "localhost")
{
    XTlsConnectDesc desc  = {};
    desc.size             = sizeof(desc);
    desc.version          = 1;
    desc.host             = "10.0.2.2";
    desc.server_name      = name;
    desc.port             = port;
    desc.total_timeout_ms = 30000;
    desc.ca_data          = probe_ca;
    desc.ca_bytes         = sizeof(probe_ca) - 1;
    XTlsHandle h          = 0;
    XNetResult result     = xapi_TlsConnectStart(&desc, &h);
    check("tls-start", !result, result);
    return h;
}

static XTlsPeerInfo tls_info(XTlsHandle h)
{
    XTlsPeerInfo info = {};
    info.size         = sizeof(info);
    info.version      = 1;
    XNetResult result = xapi_TlsGetPeerInfo(h, &info);
    check("tls-info", !result, result);
    return info;
}

static void tls_roundtrip(unsigned port, const char *protocol)
{
    XTlsHandle h      = tls_start(port);
    uint32_t   events = 0;
    XNetResult result = xapi_TlsWait(h, XTLS_EVENT_READY, &blocking, &events);
    auto       info   = tls_info(h);
    check("tls-verified-ready", result == 1 && (events & XTLS_EVENT_READY) && !info.verify_flags, info.result);
    if (!(events & XTLS_EVENT_READY))
    {
        xapi_TlsClose(h);
        return;
    }
    check(protocol, !strcmp(info.protocol, protocol));
    const char request[] = "GET /binary HTTP/1.1\r\nHost: localhost\r\n\r\n";
    unsigned   sent      = 0;
    while (sent < sizeof(request) - 1)
    {
        result = xapi_TlsSend(h, request + sent, sizeof(request) - 1 - sent, &blocking);
        if (result <= 0) break;
        sent += unsigned(result);
    }
    check("tls-send", sent == sizeof(request) - 1, result);
    char     response[512];
    unsigned got = 0;
    while (got < sizeof(response))
    {
        result = xapi_TlsReceive(h, response + got, sizeof(response) - got, &blocking);
        if (result <= 0) break;
        got += unsigned(result);
    }
    check("tls-binary-and-close-notify",
          result == 0 && got >= sizeof(binary) && !memcmp(response + got - sizeof(binary), binary, sizeof(binary)),
          result);
    result = xapi_TlsShutdown(h, &blocking);
    check("tls-shutdown", !result, result);
    check("tls-close", !xapi_TlsClose(h));
    check("tls-handle-revoked", xapi_TlsClose(h) == -EBADF);
}

static void rejected(unsigned port, const char *name, uint32_t flag)
{
    XTlsHandle h      = tls_start(port, name);
    uint32_t   events = 0;
    XNetResult result = xapi_TlsWait(h, XTLS_EVENT_READY, &blocking, &events);
    auto       info   = tls_info(h);
    check("tls-reject-certificate",
          result == 1 && (events & XTLS_ERROR) && info.result == -EACCES && info.failure == XTLS_FAILURE_VERIFY &&
              (info.verify_flags & flag),
          info.result);
    check("tls-reject-close", !xapi_TlsClose(h));
}

static void http_roundtrip(unsigned port, bool secure, const char *path, bool post = false, XNetResult expected = 0)
{
    char url[160];
    snprintf(url, sizeof(url), "%s://10.0.2.2:%u%s", secure ? "https" : "http", port, path);
    XHttpHeader headers[] = {
        {"X-Probe", "native"}
    };
    XHttpRequestDesc desc   = {};
    desc.size               = sizeof(desc);
    desc.version            = 1;
    desc.url                = url;
    desc.method             = post ? "POST" : "GET";
    desc.headers            = headers;
    desc.header_count       = 1;
    desc.max_redirects      = 3;
    desc.total_timeout_ms   = 30000;
    desc.max_response_bytes = 1024;
    if (post)
    {
        desc.body       = binary;
        desc.body_bytes = sizeof(binary);
    }
    desc.ca_data       = probe_ca;
    desc.ca_bytes      = sizeof(probe_ca) - 1;
    XHttpHandle h      = 0;
    XNetResult  result = xapi_HttpRequestStart(&desc, &h);
    check("http-start", !result, result);
    // Start must own URL/body/header metadata when the caller changes it.
    memset(url, 'x', strlen(url));
    uint32_t events = 0;
    result          = xapi_HttpWait(h, XHTTP_HEADERS_READY, &blocking, &events);
    check("http-wait", result == 1 && (events & (XHTTP_HEADERS_READY | XHTTP_ERROR)), result);
    char     data[64];
    unsigned got = 0;
    while (got < sizeof(data))
    {
        result = xapi_HttpRead(h, data + got, 2, &blocking);
        if (result <= 0) break;
        got += unsigned(result);
    }
    if (!expected)
    {
        check("http-stream-binary", result == 0 && got == sizeof(binary) && !memcmp(data, binary, sizeof(binary)),
              result);
        XHttpResponseInfo info = {};
        info.size              = sizeof(info);
        info.version           = 1;
        result                 = xapi_HttpGetResponseInfo(h, &info);
        check("http-complete",
              !result && info.state == XHTTP_COMPLETE && info.status_code == 200 && info.body_bytes == sizeof(binary),
              result);
        if (!strcmp(path, "/redirect")) check("http-relative-redirect", info.redirects == 1);
        char     header[16];
        uint32_t required;
        result = xapi_HttpGetHeader(h, "x-test", 0, header, sizeof(header), &required);
        check("http-owned-header", !result && !strcmp(header, "secure"), result);
        if (secure)
        {
            XTlsPeerInfo tls = {};
            tls.size         = sizeof(tls);
            tls.version      = 1;
            result           = xapi_HttpGetTlsInfo(h, &tls);
            check("https-ip-san", !result && tls.state == XTLS_READY && !tls.verify_flags, result);
        }
    }
    else
        check("http-reject-broken-response", result == expected, result);
    check("http-close", !xapi_HttpClose(h));
}

static void run_finished(char *path)
{
    char *args[] = {path, NULL};
    int   pid    = int(xapi_SpawnInherited(path, args));
    int   status = -1;
    int   waited = pid > 0 ? waitpid(pid, &status, 0) : -1;
    check(path, waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, status);
}

static void run_window(char *path)
{
    char               *args[] = {path, NULL};
    int                 pid    = int(xapi_SpawnInherited(path, args));
    bool                window = false;
    static XapiTaskInfo tasks[128];
    for (unsigned attempt = 0; pid > 0 && attempt < 500; ++attempt)
    {
        unsigned count = unsigned(xapi_GetTaskList(tasks, 128));
        if (count > 128) count = 128;
        for (unsigned i = 0; i < count; ++i)
            if (tasks[i].pid == unsigned(pid) && tasks[i].window_count && tasks[i].cpu_runtime_ticks) window = true;
        if (window) break;
        xapi_Sleep(10);
    }
    check(path, window, pid);
    xapi_Sleep(500);
    if (pid > 0)
    {
        XNetResult killed = XNetResult(xapi_KillProcess(unsigned(pid)));
        // Administrative termination reparents to the kernel reaper; it does
        // not leave a waitpid child for the original parent.
        bool       removed = false;
        for (unsigned attempt = 0; attempt < 500; ++attempt)
        {
            bool     found = false;
            unsigned count = unsigned(xapi_GetTaskList(tasks, 128));
            if (count > 128) count = 128;
            for (unsigned i = 0; i < count; ++i)
                if (tasks[i].pid == unsigned(pid)) found = true;
            if (!found)
            {
                removed = true;
                break;
            }
            xapi_Sleep(10);
        }
        check("representative-window-removed", killed == 0 && removed, killed);
    }
}

extern "C" int main(int, char **, char **)
{
    xapi_OutputSerial((char *)"XHTTP_RUNTIME START\n");
    XNetCapabilities caps       = {};
    caps.size                   = sizeof(caps);
    caps.version                = 1;
    XNetInterfaceInfo interface = {};
    interface.size              = sizeof(interface);
    interface.version           = 1;
    for (unsigned i = 0; i < 1500; ++i)
    {
        xapi_NetGetCapabilities(&caps);
        xapi_NetGetInterfaceInfo(0, &interface);
        if (caps.backend_present && (interface.flags & XNET_ADDRESS_READY)) break;
        xapi_Sleep(10);
    }
    check("backend-ready", caps.backend_present && (interface.flags & XNET_ADDRESS_READY));
    unsigned char entropy[64];
    XNetResult    result = xapi_secure_random(entropy, sizeof(entropy));
    check("kernel-secure-entropy", !result, result);
    tls_roundtrip(PROBE_TRUSTED_PORT, "TLSv1.3");
    tls_roundtrip(PROBE_TLS12_PORT, "TLSv1.2");
    rejected(PROBE_TRUSTED_PORT, "wrong.test", XTLS_CERT_NAME);
    rejected(PROBE_EXPIRED_PORT, "localhost", XTLS_CERT_EXPIRED);
    rejected(PROBE_FUTURE_PORT, "localhost", XTLS_CERT_FUTURE);
    rejected(PROBE_UNTRUSTED_PORT, "localhost", XTLS_CERT_UNTRUSTED);
    http_roundtrip(PROBE_PLAIN_PORT, false, "/binary");
    http_roundtrip(PROBE_TRUSTED_PORT, true, "/binary");
    http_roundtrip(PROBE_TRUSTED_PORT, true, "/chunked");
    http_roundtrip(PROBE_TRUSTED_PORT, true, "/redirect");
    http_roundtrip(PROBE_TRUSTED_PORT, true, "/echo", true);
    http_roundtrip(PROBE_TRUSTED_PORT, true, "/truncated", false, -EPROTO);
    http_roundtrip(PROBE_TRUSTED_PORT, true, "/raw-close", false, -EPROTO);
    http_roundtrip(PROBE_EXPIRED_PORT, true, "/binary", false, -EACCES);
    XNetHandle cancel = 0;
    xapi_NetCreateCancel(&cancel);
    XHttpRequestDesc desc = {};
    desc.size             = sizeof(desc);
    desc.version          = 1;
    desc.url              = "http://10.0.2.2/";
    desc.cancel           = cancel;
    XHttpHandle h         = 0;
    check("http-cancel-start", !xapi_HttpRequestStart(&desc, &h));
    xapi_NetSignalCancel(cancel);
    char byte;
    result = xapi_HttpRead(h, &byte, 1, &blocking);
    check("http-cancel", result == XNET_CANCELLED, result);
    xapi_HttpClose(h);
    xapi_NetClose(cancel);
    for (unsigned i = 0; i < 200; ++i)
    {
        if (xapi_HttpRequestStart(&desc, &h) != -EBADF)
        {
            ++failures;
            break;
        }
        desc.cancel = 0;
        if (xapi_HttpRequestStart(&desc, &h) || xapi_HttpClose(h))
        {
            ++failures;
            break;
        }
        desc.cancel = cancel;
    }
    check("http-repeated-reclamation", failures == 0);
    xhttp_request_t legacy = {"GET", "10.0.2.2", PROBE_TRUSTED_PORT, "/binary", NULL, NULL, NULL};
    result                 = xtls_request(&legacy, legacy_receive, NULL);
    check("legacy-https-verified",
          result == XHTTP_OK && legacy_bytes >= sizeof(binary) &&
              !memcmp(legacy_reply + legacy_bytes - sizeof(binary), binary, sizeof(binary)),
          result);
    legacy.port = PROBE_EXPIRED_PORT;
    result      = xtls_request(&legacy, legacy_receive, NULL);
    check("legacy-https-reject-expired", result == XHTTP_ERR_TLS_VERIFY, result);
    run_finished((char *)"/apps/xhttp-probe/sigtest.elf");
    run_finished((char *)"/apps/xhttp-probe/libctest.elf");
    run_finished((char *)"/apps/xhttp-probe/posixdemo.elf");
    run_window((char *)"/apps/system/shell/shell.elf");
    run_window((char *)"/apps/xhttp-probe/calc.elf");
    run_window((char *)"/apps/xhttp-probe/netcfg.elf");
    char message[100];
    snprintf(message, sizeof(message), "XHTTP_RUNTIME COMPLETE failures=%u\n", failures);
    probe_report::append(message);
    bool saved = probe_report::save("/xhttp-result.txt");
    xapi_Sleep(200);
    xapi_OutputSerial(message);
    return failures || !saved ? 1 : 0;
}
