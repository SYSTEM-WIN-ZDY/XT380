// SPDX-License-Identifier: Apache-2.0
#include "ipv6_probe_config.h"
#include <errno.h>
#include <x3api.h>
#include <xhttp.h>
#include <xnet_dns.h>
#include <xnet_manager.h>

#ifndef IPV6_TCP_PORT
#    define IPV6_TCP_PORT  33820
#    define IPV6_UDP_PORT  33821
#    define IPV6_WITH_IPV4 1
#endif

static unsigned failures;
static void     check(const char *label, bool ok, XNetResult result = 0)
{
    char text[180];
    snprintf(text, sizeof(text), "XNET_IPV6 %s %s result=%lld\n", ok ? "PASS" : "FAIL", label, result);
    xapi_OutputSerial(text);
    if (!ok) ++failures;
}

static void resolve(const char *host, uint32_t family)
{
    XNetResolveDesc desc = {
        sizeof(desc), 1, host, family, 0, 443, 0, 5000, 0, {0, 0}
    };
    XNetHandle    query  = 0;
    XNetResult    result = xapi_NetResolveStart(&desc, &query);
    XNetIoOptions io     = {sizeof(io), 1, 6000, 0, 0};
    XNetWaitItem  item   = {sizeof(item), 1, query, XNET_DONE, 0, 0};
    if (!result) result = xapi_NetWaitMany(&item, 1, &io);
    XNetEndpoint answer;
    uint32_t     count = 0;
    if (result == 1) result = xapi_NetResolveGetResult(query, &answer, 1, &count);
    check("aaaa-over-ipv6-dns",
          !result && count == 1 && answer.address.family == XNET_IPV6 && answer.address.bytes[0] == 0xfd &&
              answer.port == 443,
          result);
    xapi_NetClose(query);
}

static void http(const char *host, unsigned port, bool secure, const char *path)
{
    char url[200];
    snprintf(url, sizeof(url), "%s://%s:%u%s", secure ? "https" : "http", host, port, path);
    XHttpRequestDesc desc = {};
    desc.size             = sizeof(desc);
    desc.version          = 1;
    desc.url              = url;
    desc.total_timeout_ms = 15000;
    desc.max_redirects    = 4;
    if (secure)
    {
        desc.ca_data  = probe_ca;
        desc.ca_bytes = sizeof(probe_ca) - 1;
    }
    XHttpHandle request = 0;
    XNetResult  result  = xapi_HttpRequestStart(&desc, &request);
    check("http6-start", !result, result);
    XNetIoOptions io = {sizeof(io), 1, 16000, 0, 0};
    char          body[20];
    unsigned      got = 0;
    while (!result && got < sizeof(body))
    {
        XNetResult n = xapi_HttpRead(request, body + got, sizeof(body) - got, &io);
        if (n <= 0)
        {
            result = n;
            break;
        }
        got += unsigned(n);
    }
    const char expected[] = {'a', 0, 'b', char(255), 'z'};
    check("http6-streamed-binary", !result && got == sizeof(expected) && !memcmp(body, expected, sizeof(expected)),
          result);
    if (secure)
    {
        XTlsPeerInfo tls = {};
        tls.size         = sizeof(tls);
        tls.version      = 1;
        result           = xapi_HttpGetTlsInfo(request, &tls);
        check("https6-verified-ip-or-dns-san",
              !result && tls.state == XTLS_READY && !tls.verify_flags && tls.peer.address.family == XNET_IPV6, result);
    }
    xapi_HttpClose(request);
}

static void accept_local(const XNetAddress &address)
{
    XNetOpenDesc desc = {
        sizeof(desc), 1, XNET_IPV6, XNET_TCP, 0, 0, {0, 0}
    };
    XNetHandle   listener = 0, client = 0, accepted = 0;
    XNetEndpoint local   = {};
    local.address        = address;
    XNetIoOptions io     = {sizeof(io), 1, 5000, 0, 0};
    XNetResult    result = xapi_NetOpen(&desc, &listener);
    if (!result) result = xapi_NetBind(listener, &local);
    if (!result) result = xapi_NetListen(listener, 2);
    check("tcp6-bind-listen", !result, result);
    XNetSocketInfo info = {};
    info.size           = sizeof(info);
    info.version        = 1;
    if (!result) result = xapi_NetQuery(listener, &info);
    if (!result) result = xapi_NetOpen(&desc, &client);
    if (!result) result = xapi_NetConnect(client, &info.local, NULL);
    check("tcp6-local-connect", result == 0 || result == -EINPROGRESS, result);
    XNetEndpoint peer;
    result = xapi_NetAccept(listener, &accepted, &peer, &io);
    check("tcp6-accept-family-and-scope",
          !result && peer.address.family == XNET_IPV6 && peer.address.scope_id == address.scope_id, result);
    result = xapi_NetSend(accepted, "a\0b", 3, &io);
    char data[3];
    if (result == 3) result = xapi_NetReceive(client, data, sizeof(data), &io);
    check("tcp6-local-stream", result == 3 && !memcmp(data, "a\0b", 3), result);
    xapi_NetClose(accepted);
    xapi_NetClose(client);
    xapi_NetClose(listener);
}

extern "C" int main(int, char **, char **)
{
    xapi_OutputSerial((char *)"XNET_IPV6 START\n");
    XNetInterfaceInfo info = {};
    info.size              = sizeof(info);
    info.version           = 1;
    for (unsigned i = 0; i < 3000; ++i)
    {
        xapi_NetGetInterfaceInfo(0, &info);
        if (info.flags & XNET_IPV6_GLOBAL_READY) break;
        xapi_Sleep(10);
    }
    check("slaac-address-ready", info.flags & XNET_IPV6_GLOBAL_READY, info.flags);
    check("router-advertisement", info.flags & XNET_IPV6_DEFAULT_ROUTE, info.flags);
    check("ipv4-readiness-independent", bool(info.flags & XNET_ADDRESS_READY) == bool(IPV6_WITH_IPV4), info.flags);
    if (IPV6_EXPECT_SAVED)
    {
        XNetConfigStatus status = {};
        status.size             = sizeof(status);
        status.version          = 1;
        XNetResult boot         = xapi_NetGetConfigStatus(&status);
        check("ipv6-dns-cold-boot-applied", !boot && (status.flags & XNET_CONFIG_APPLIED), status.apply_result);
        XNetDnsConfig dns = {};
        dns.size          = sizeof(dns);
        dns.version       = 1;
        boot              = xapi_NetGetDnsConfig(&dns);
        check("ipv6-dns-cold-boot-restored",
              !boot && dns.method == XNET_DNS_MANUAL && dns.server_count == 2 && dns.servers[0].family == XNET_IPV6 &&
                  dns.servers[0].bytes[15] == 2,
              boot);
    }
    XNetCapabilities caps = {};
    caps.size             = sizeof(caps);
    caps.version          = 1;
    check("ipv6-capability", !xapi_NetGetCapabilities(&caps) && (caps.features & XNET_CAP_IPV6));
    XNetInterfaceAddress addresses[XNET_MAX_INTERFACE_ADDRESSES];
    uint32_t             count;
    XNetResult           result    = xapi_NetGetInterfaceAddresses(0, addresses, XNET_MAX_INTERFACE_ADDRESSES, &count);
    bool                 linklocal = false, global = false;
    XNetAddress          local_address = {};
    for (unsigned i = 0; !result && i < count; ++i)
    {
        char text[90];
        xapi_NetFormatAddress(&addresses[i].address, text, sizeof(text));
        xapi_OutputSerial(text);
        xapi_OutputSerial((char *)"\n");
        if (addresses[i].address.family != XNET_IPV6) continue;
        if (addresses[i].address.bytes[0] == 0xfe && (addresses[i].address.bytes[1] & 0xc0) == 0x80)
        {
            linklocal     = addresses[i].address.scope_id == 1;
            local_address = addresses[i].address;
        }
        else
            global = addresses[i].address.scope_id == 0;
    }
    check("enumerate-ipv6-and-linklocal-zone", !result && linklocal && global, result);
    accept_local(local_address);
    XNetAddress loopback;
    xapi_NetParseAddress("::1", &loopback);
    accept_local(loopback);
    XNetEndpoint peer = {};
    peer.port         = IPV6_TCP_PORT;
    check("parse-ipv6-peer", !xapi_NetParseAddress("fd58:4a38::2", &peer.address));
    XNetOpenDesc desc = {
        sizeof(desc), 1, XNET_IPV6, XNET_TCP, 0, 0, {0, 0}
    };
    XNetIoOptions io = {sizeof(io), 1, 5000, 0, 0};
    XNetHandle    socket;
    result = xapi_NetOpen(&desc, &socket);
    check("tcp6-open", !result, result);
    result = xapi_NetConnect(socket, &peer, &io);
    check("tcp6-connect", !result, result);
    static const char payload[] = "ipv6\0binary\xff";
    uint64_t          sent      = 0;
    result                      = xapi_NetSendAll(socket, payload, sizeof(payload), &io, &sent);
    check("tcp6-send", !result && sent == sizeof(payload), result);
    char     response[sizeof(payload)];
    unsigned got = 0;
    while (got < sizeof(response))
    {
        result = xapi_NetReceive(socket, response + got, sizeof(response) - got, &io);
        if (result <= 0) break;
        got += unsigned(result);
    }
    check("tcp6-binary-echo", got == sizeof(payload) && !memcmp(response, payload, sizeof(payload)), result);
    XNetSocketInfo connected = {};
    connected.size           = sizeof(connected);
    connected.version        = 1;
    result                   = xapi_NetQuery(socket, &connected);
    check("tcp6-address-family",
          !result && connected.local.address.family == XNET_IPV6 && connected.peer.address.family == XNET_IPV6, result);
    xapi_NetClose(socket);
    desc.transport = XNET_UDP;
    result         = xapi_NetOpen(&desc, &socket);
    check("udp6-open", !result, result);
    peer.port = IPV6_UDP_PORT;
    result    = xapi_NetSendTo(socket, &peer, payload, sizeof(payload), &io);
    check("udp6-send", result == sizeof(payload), result);
    XNetDatagramInfo datagram = {};
    datagram.size             = sizeof(datagram);
    datagram.version          = 1;
    result                    = xapi_NetReceiveFrom(socket, response, sizeof(response), &datagram, &io);
    check("udp6-echo-and-source",
          result == sizeof(payload) && !memcmp(response, payload, sizeof(payload)) &&
              datagram.source.address.family == XNET_IPV6 && datagram.source.port == IPV6_UDP_PORT,
          result);
    result = xapi_NetConnect(socket, &peer, &io);
    check("udp6-connect", !result, result);
    char large[1453] = {};
    result           = xapi_NetSend(socket, large, sizeof(large), &io);
    check("udp6-mtu-limit", result == -EMSGSIZE, result);
    result = xapi_NetSend(socket, NULL, 0, &io);
    check("udp6-send-empty", !result, result);
    result = xapi_NetReceiveFrom(socket, response, sizeof(response), &datagram, &io);
    check("udp6-receive-empty", !result && !datagram.original_bytes, result);
    result = xapi_NetSend(socket, "truncate", 8, &io);
    check("udp6-connected-send", result == 8, result);
    result = xapi_NetReceiveFrom(socket, response, 2, &datagram, &io);
    check("udp6-truncation",
          result == 2 && datagram.original_bytes == 100 && (datagram.flags & XNET_DATAGRAM_TRUNCATED), result);
    XNetEndpoint invalid     = peer;
    invalid.address.scope_id = 1;
    check("global-zone-rejected", xapi_NetSendTo(socket, &invalid, payload, sizeof(payload), &io) == -EINVAL);
    xapi_NetParseAddress("fe80::2%2", &invalid.address);
    check("unknown-zone-rejected", xapi_NetSendTo(socket, &invalid, payload, sizeof(payload), &io) == -ENODEV);
    xapi_NetParseAddress("::ffff:10.0.2.2", &invalid.address);
    check("mapped-address-rejected", xapi_NetSendTo(socket, &invalid, payload, sizeof(payload), &io) == -EAFNOSUPPORT);
    xapi_NetParseAddress("10.0.2.2", &invalid.address);
    check("socket-family-isolation", xapi_NetSendTo(socket, &invalid, payload, sizeof(payload), &io) == -EAFNOSUPPORT);
    xapi_NetClose(socket);
    XNetDnsConfig dns = {sizeof(dns), 1, 1, XNET_DNS_MANUAL, 2, 0, {}};
    xapi_NetParseAddress("fd58:4a38::2", &dns.servers[0]);
    xapi_NetParseAddress("fd58:4a38::53", &dns.servers[1]);
    result = xapi_NetApplyDnsConfig(&dns);
    check("ipv6-dns-servers-apply", !result, result);
    resolve("v6.test", XNET_IPV6);
    resolve("v6.test", 0);
    http("[fd58:4a38::2]", PROBE_PLAIN_PORT, false, "/binary");
    http("[fd58:4a38::2]", PROBE_TRUSTED_PORT, true, "/chunked");
    http("v6.test", PROBE_TRUSTED_PORT, true, "/redirect");
    http("fallback.test", PROBE_TRUSTED_PORT, true, "/binary");
    if (!IPV6_WITH_IPV4)
    {
        XNetDnsConfig automatic = {sizeof(automatic), 1, 1, XNET_DNS_AUTO, 0, 0, {}};
        result                  = xapi_NetApplyDnsConfig(&automatic);
        check("ipv6-only-auto-dns", !result, result);
        bool learned = false;
        for (unsigned i = 0; i < 1000; ++i)
        {
            XNetDnsConfig current = {};
            current.size          = sizeof(current);
            current.version       = 1;
            if (!xapi_NetGetDnsConfig(&current))
                for (unsigned n = 0; n < current.server_count; ++n)
                    learned |= current.servers[n].family == XNET_IPV6 && current.servers[n].bytes[0] == 0xfd;
            if (learned) break;
            xapi_Sleep(10);
        }
        check("rdnss-from-router-advertisement", learned);
        xapi_NetApplyDnsConfig(&dns);
    }
    XNetSavedConfig saved = {};
    saved.size            = sizeof(saved);
    saved.version         = 1;
    result                = xapi_NetGetSavedConfig(&saved);
    if (!result)
    {
        saved.flags = XNET_SAVED_ENABLED;
        saved.ipv4  = {sizeof(XNetInterfaceConfig), 1, 1, XNET_CONFIG_DHCP, {}, {}, 0, 0};
        saved.dns   = dns;
        result      = xapi_NetSaveConfig(&saved);
    }
    check("ipv6-dns-save", !result, result);
    if (!result) result = xapi_NetReloadConfig();
    check("ipv6-dns-reload", !result, result);
    XNetDnsConfig restored = {};
    restored.size          = sizeof(restored);
    restored.version       = 1;
    result                 = xapi_NetGetDnsConfig(&restored);
    check("ipv6-dns-restored",
          !result && restored.server_count == 2 && !memcmp(restored.servers, dns.servers, sizeof(dns.servers)), result);
    char text[90];
    snprintf(text, sizeof(text), "XNET_IPV6 COMPLETE failures=%u\n", failures);
    xapi_OutputSerial(text);
    return failures ? 1 : 0;
}
