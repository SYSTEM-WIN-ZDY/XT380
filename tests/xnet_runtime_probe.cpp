// SPDX-License-Identifier: Apache-2.0
// Disposable user ELF, launched in place of login by run_xnet_qemu.py.
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <x3api.h>
#include <xnet.h>
#include <xnet_dns.h>
#include <xnet_manager.h>
#include <xposix/socket.h>

#ifndef XNET_PROBE_TCP_PORT
#    define XNET_PROBE_TCP_PORT 33803
#    define XNET_PROBE_UDP_PORT 33804
#endif

#ifndef XNET_PROBE_STRESS
#    define XNET_PROBE_STRESS 0
#endif

static unsigned failures;
static void     check(const char *name, bool ok, XNetResult result = 0)
{
    char message[180];
    snprintf(message, sizeof(message), "XNET_RUNTIME %s %s result=%lld\n", ok ? "PASS" : "FAIL", name, result);
    xapi_OutputSerial(message);
    if (!ok) ++failures;
}

static XNetEndpoint host(uint16_t port)
{
    XNetEndpoint endpoint = {};
    xapi_NetParseAddress("10.0.2.2", &endpoint.address);
    endpoint.port = port;
    return endpoint;
}

#ifdef XNET_PROBE_WIFI_ALIAS
static void check_wifi_profile_guard()
{
    static const char expected[] = "access control fixture\n";
    auto fd = (int64_t)enter_syscall(SYS_OPEN, (uint64_t)"/etc/xnet-profile-guard.txt", O_RDONLY, 0, 0, 0, 0);
    char data[sizeof(expected)] = {};
    auto count = fd < 0 ? fd : (int64_t)enter_syscall(SYS_READ, fd, (uint64_t)data, sizeof(data), 0, 0, 0);
    check("wifi-profile-control-readable", count == sizeof(expected) - 1 && !memcmp(data, expected, sizeof(expected) - 1),
          count);
    if (fd >= 0) enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);

    static const char *profiles[] = {"/config/network/wifi.conf", "/config/network/wifi.conf.",
                                     XNET_PROBE_WIFI_ALIAS, XNET_PROBE_WIFI_ALIAS ".",
                                     "/config/network/wifi.0.cfg", XNET_PROBE_WIFI_RECORD_ALIAS};
    static const struct { int flags; const char *operation; } cases[] = {
        {O_RDONLY, "read"}, {O_WRONLY | O_TRUNC, "truncate"}, {O_CREAT | O_WRONLY | O_TRUNC, "create-truncate"},
    };
    for (unsigned i = 0; i < sizeof(profiles) / sizeof(*profiles); ++i)
    {
        for (const auto &test : cases)
        {
            fd = (int64_t)enter_syscall(SYS_OPEN, (uint64_t)profiles[i], test.flags, 0600, 0, 0, 0);
            char label[120];
            snprintf(label, sizeof(label), "wifi-profile-%s %s", test.operation, profiles[i]);
            // The VFS can reject alternate on-disk spellings during name lookup.
            check(label, fd == -EACCES || (i != 0 && !(test.flags & O_CREAT) && fd == -ENOENT), fd);
            if (fd >= 0) enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
        }
    }
}
#endif

extern "C" int main(int, char **, char **)
{
    xapi_OutputSerial((char *)"XNET_RUNTIME START\n");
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
    check("ipv4-capabilities", (caps.features & (XNET_CAP_TCP | XNET_CAP_UDP | XNET_CAP_IPV4)) ==
                                       (XNET_CAP_TCP | XNET_CAP_UDP | XNET_CAP_IPV4) &&
                                   (caps.features & XNET_CAP_IPV6));
    XNetIoOptions io   = {sizeof(io), 1, 5000, 0, 0};
    XNetOpenDesc  desc = {
        sizeof(desc), 1, XNET_IPV4, XNET_TCP, 0, 0, {0, 0}
    };
    XNetHandle socket = 0;
    XNetResult result = xapi_NetOpen(&desc, &socket);
    check("tcp-open", result == 0, result);
    XNetEndpoint endpoint = host(XNET_PROBE_TCP_PORT);
    result                = xapi_NetConnect(socket, &endpoint, &io);
    check("tcp-connect", result == 0, result);
    static const char payload[] = "XNet\0binary\xff";
    uint64_t          sent      = 0;
    result                      = xapi_NetSendAll(socket, payload, sizeof(payload), &io, &sent);
    check("tcp-send-all", result == 0 && sent == sizeof(payload), result);
    char     reply[sizeof(payload)] = {};
    uint64_t got                    = 0;
    while (got < sizeof(reply))
    {
        result = xapi_NetReceive(socket, reply + got, sizeof(reply) - got, &io);
        if (result <= 0) break;
        got += result;
    }
    check("tcp-binary-echo", got == sizeof(payload) && !memcmp(reply, payload, sizeof(payload)), result);
#if XNET_PROBE_STRESS
    // Exceed the RTL8139 RX ring and a complete 256-entry VirtIO queue many times.
    bool tcp_bulk_ok = got == sizeof(payload);
    uint8_t block[4096], echoed[4096];
    for (uint32_t sequence = 0; sequence < 128 && tcp_bulk_ok; ++sequence)
    {
        for (uint32_t i = 0; i < sizeof(block); ++i) block[i] = (uint8_t)(i * 29 + sequence * 17);
        sent = 0;
        result = xapi_NetSendAll(socket, block, sizeof(block), &io, &sent);
        got = 0;
        if (result || sent != sizeof(block)) { tcp_bulk_ok = false; break; }
        while (got < sizeof(echoed))
        {
            result = xapi_NetReceive(socket, echoed + got, sizeof(echoed) - got, &io);
            if (result <= 0) break;
            got += result;
        }
        tcp_bulk_ok = got == sizeof(echoed) && !memcmp(block, echoed, sizeof(block));
    }
    check("tcp-ring-reuse-512k", tcp_bulk_ok, result);
#endif
    XNetSocketInfo status = {};
    status.size           = sizeof(status);
    status.version        = 1;
    result                = xapi_NetQuery(socket, &status);
    check("tcp-stable-result", !result && status.state == XNET_CONNECTED && !status.connection_result, result);
    result = xapi_NetShutdown(socket, XNET_SHUT_SEND);
    check("tcp-half-close", !result, result);
    check("tcp-close", xapi_NetClose(socket) == 0);

    desc.transport = XNET_UDP;
    result         = xapi_NetOpen(&desc, &socket);
    check("udp-open", !result, result);
    endpoint = host(XNET_PROBE_UDP_PORT);
    result   = xapi_NetSendTo(socket, &endpoint, NULL, 0, &io);
    check("udp-send-empty", result == 0, result);
    XNetDatagramInfo datagram = {};
    datagram.size             = sizeof(datagram);
    datagram.version          = 1;
    char bytes[7];
    result = xapi_NetReceiveFrom(socket, bytes, sizeof(bytes), &datagram, &io);
    check("udp-receive-empty", result == 0 && datagram.original_bytes == 0 && !datagram.flags, result);
    result = xapi_NetSendTo(socket, &endpoint, "truncate", 8, &io);
    check("udp-send", result == 8, result);
    result = xapi_NetReceiveFrom(socket, bytes, sizeof(bytes), &datagram, &io);
    check("udp-truncation", result == 7 && datagram.original_bytes == 100 && datagram.flags == XNET_DATAGRAM_TRUNCATED,
          result);
#if XNET_PROBE_STRESS
    bool udp_bulk_ok = true;
    uint8_t packet[1200], udp_reply[1200];
    for (uint32_t sequence = 0; sequence < 384 && udp_bulk_ok; ++sequence)
    {
        for (uint32_t i = 0; i < sizeof(packet); ++i) packet[i] = (uint8_t)(i * 7 + sequence * 13);
        for (uint32_t i = 0; i < 4; ++i) packet[i] = (uint8_t)(sequence >> (8 * i));
        result = xapi_NetSendTo(socket, &endpoint, packet, sizeof(packet), &io);
        if (result != sizeof(packet)) { udp_bulk_ok = false; break; }
        result = xapi_NetReceiveFrom(socket, udp_reply, sizeof(udp_reply), &datagram, &io);
        udp_bulk_ok = result == sizeof(packet) && datagram.original_bytes == sizeof(packet) &&
                      !datagram.flags && !memcmp(packet, udp_reply, sizeof(packet));
    }
    check("udp-ring-reuse-384", udp_bulk_ok, result);
#endif
    XNetIoOptions short_wait = {sizeof(short_wait), 1, 30, 0, 0};
    result                   = xapi_NetReceiveFrom(socket, bytes, sizeof(bytes), &datagram, &short_wait);
    check("udp-timeout", result == -ETIMEDOUT, result);
    XNetHandle cancel = 0;
    check("cancel-create", !xapi_NetCreateCancel(&cancel));
    check("cancel-signal", !xapi_NetSignalCancel(cancel));
    short_wait.cancel = cancel;
    result            = xapi_NetReceiveFrom(socket, bytes, sizeof(bytes), &datagram, &short_wait);
    check("cancel-return", result == XNET_CANCELLED, result);
    xapi_NetClose(cancel);
    xapi_NetClose(socket);

    XNetResolveDesc resolve = {
        sizeof(resolve), 1, "10.0.2.2", XNET_IPV4, 0, 80, 0, 1000, 0, {0, 0}
    };
    XNetHandle query = 0;
    result           = xapi_NetResolveStart(&resolve, &query);
    check("resolver-start", !result, result);
    XNetWaitItem item = {sizeof(item), 1, query, XNET_DONE, 0, 380};
    result            = xapi_NetWaitMany(&item, 1, &io);
    check("resolver-wait", result == 1 && (item.ready & XNET_DONE) && item.tag == 380, result);
    uint32_t     count = 0;
    XNetEndpoint resolved;
    result = xapi_NetResolveGetResult(query, &resolved, 1, &count);
    check("resolver-result", !result && count == 1 && resolved.port == 80 && resolved.address.bytes[0] == 10, result);
    xapi_NetClose(query);
    XNetHandle watch;
    check("watch-create", !xapi_NetWatchCreate(0, &watch));
    XNetChange change = {sizeof(change), 1, 0, 0, 0};
    result            = xapi_NetWatchRead(watch, &change);
    check("watch-no-spurious-change", result == -EAGAIN, result);
    XNetInterfaceAddress address = {};
    uint32_t address_count = 0;
    XNetInterfaceAddress addresses[XNET_MAX_INTERFACE_ADDRESSES];
    result = xapi_NetGetInterfaceAddresses(0, addresses, XNET_MAX_INTERFACE_ADDRESSES, &address_count);
    for (uint32_t i = 0; !result && i < address_count; ++i)
        if (addresses[i].address.family == XNET_IPV4) address = addresses[i];
    check("interface-address", !result && address.address.family == XNET_IPV4, result);
    XNetInterfaceConfig config = {};
    config.size = sizeof(config);
    config.version = 1;
    config.method = XNET_CONFIG_STATIC;
    config.address = address.address;
    config.gateway = interface.gateway;
    config.prefix_bits = address.prefix_bits;
    result = xapi_NetApplyInterfaceConfig(&config);
    check("config-static", !result, result);
    result = xapi_NetGetInterfaceInfo(0, &interface);
    check("config-static-state", !result && interface.ipv4_method == XNET_CONFIG_STATIC, result);
    result = xapi_NetWatchRead(watch, &change);
    check("watch-config-change", !result, result);
    XNetDnsConfig manual_dns = {};
    manual_dns.size = sizeof(manual_dns);
    manual_dns.version = 1;
    manual_dns.method = XNET_DNS_MANUAL;
    manual_dns.server_count = 1;
    xapi_NetParseAddress("10.0.2.3", &manual_dns.servers[0]);
    result = xapi_NetApplyDnsConfig(&manual_dns);
    check("config-dns-manual", !result, result);
    XNetDnsConfig read_dns = {};
    read_dns.size = sizeof(read_dns);
    read_dns.version = 1;
    result = xapi_NetGetDnsConfig(&read_dns);
    check("config-dns-state", !result && read_dns.method == XNET_DNS_MANUAL && read_dns.server_count == 1 &&
          read_dns.servers[0].bytes[3] == 3, result);
    XNetDnsConfig auto_dns = {};
    auto_dns.size = sizeof(auto_dns);
    auto_dns.version = 1;
    auto_dns.method = XNET_DNS_AUTO;
    result = xapi_NetApplyDnsConfig(&auto_dns);
    check("config-auto-with-static-refused", result == -EOPNOTSUPP, result);
    config = {};
    config.size = sizeof(config);
    config.version = 1;
    config.method = XNET_CONFIG_DHCP;
    result = xapi_NetApplyInterfaceConfig(&config);
    check("config-dhcp", !result, result);
    result = xapi_NetApplyDnsConfig(&auto_dns);
    check("config-dns-auto", !result, result);
    for (unsigned i = 0; i < 1000; ++i)
    {
        xapi_NetGetInterfaceInfo(0, &interface);
        if (interface.flags & XNET_ADDRESS_READY) break;
        xapi_Sleep(10);
    }
    result = xapi_NetGetDnsConfig(&read_dns);
    check("config-dhcp-restored", !result && (interface.flags & XNET_ADDRESS_READY) &&
          read_dns.method == XNET_DNS_AUTO, result);
    xapi_NetClose(watch);
#ifdef XNET_PROBE_WIFI_ALIAS
    check_wifi_profile_guard();
#endif

    // Lower the test process before configuration mutation: the kernel worker
    // must not lend its own privileged identity to the submitting application.
    xapi_LiftPermissions(XUT_Visitor);
    XNetDnsConfig dns = {};
    dns.size          = sizeof(dns);
    dns.version       = 1;
    dns.method        = XNET_DNS_MANUAL;
    dns.server_count  = 1;
    xapi_NetParseAddress("10.0.2.3", &dns.servers[0]);
    result = xapi_NetApplyDnsConfig(&dns);
    check("config-permission", result == -EACCES, result);
    bool handles_ok = true;
    for (unsigned i = 0; i < 300; ++i)
    {
        if (xapi_NetCreateCancel(&cancel) || xapi_NetClose(cancel))
        {
            handles_ok = false;
            break;
        }
    }
    check("repeated-handle-reclamation", handles_ok);
    char message[100];
    snprintf(message, sizeof(message), "XNET_RUNTIME COMPLETE failures=%u\n", failures);
    xapi_OutputSerial(message);
    return failures ? 1 : 0;
}
