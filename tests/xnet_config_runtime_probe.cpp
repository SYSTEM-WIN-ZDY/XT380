// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <fcntl.h>
#include <x3api.h>
#include <xnet_manager.h>

#ifndef CONFIG_PROBE_PHASE
#    define CONFIG_PROBE_PHASE 1
#    define CONFIG_PROBE_PORT  33807
#endif

static unsigned      failures;
static XNetIoOptions io = {sizeof(io), 1, 10000, 0, 0};

static void check(const char *label, bool ok, XNetResult result = 0)
{
    char line[200];
    snprintf(line, sizeof(line), "XNET_CONFIG_RUNTIME %s phase=%u %s result=%lld\n", ok ? "PASS" : "FAIL",
             CONFIG_PROBE_PHASE, label, result);
    xapi_OutputSerial(line);
    if (!ok) ++failures;
}

static XNetInterfaceInfo runtime()
{
    XNetInterfaceInfo info = {};
    info.size              = sizeof(info);
    info.version           = 1;
    XNetResult result      = xapi_NetGetInterfaceInfo(0, &info);
    check("runtime-info", !result, result);
    return info;
}

static XNetSavedConfig saved(XNetResult expected = 0)
{
    XNetSavedConfig result = {};
    result.size            = sizeof(result);
    result.version         = 1;
    XNetResult error       = xapi_NetGetSavedConfig(&result);
    check("read-saved", error == expected, error);
    return result;
}

static XNetConfigStatus status()
{
    XNetConfigStatus result = {};
    result.size             = sizeof(result);
    result.version          = 1;
    XNetResult error        = xapi_NetGetConfigStatus(&result);
    check("restore-status", !error, error);
    return result;
}

static void wait_ready()
{
    XNetInterfaceInfo info = {};
    info.size              = sizeof(info);
    info.version           = 1;
    XNetConfigStatus boot  = {};
    boot.size              = sizeof(boot);
    boot.version           = 1;
    for (unsigned i = 0; i < 2500; ++i)
    {
        xapi_NetGetInterfaceInfo(0, &info);
        xapi_NetGetConfigStatus(&boot);
        if ((info.flags & XNET_ADDRESS_READY) && (boot.flags & XNET_CONFIG_DONE)) break;
        xapi_Sleep(10);
    }
    check("boot-network-ready", (info.flags & XNET_ADDRESS_READY) && (boot.flags & XNET_CONFIG_DONE));
}

static void check_static()
{
    auto                 info = runtime();
    XNetInterfaceAddress address = {}, addresses[XNET_MAX_INTERFACE_ADDRESSES];
    uint32_t             count;
    XNetResult           result = xapi_NetGetInterfaceAddresses(0, addresses, XNET_MAX_INTERFACE_ADDRESSES, &count);
    for (uint32_t i = 0; !result && i < count; ++i)
        if (addresses[i].address.family == XNET_IPV4) address = addresses[i];
    check("restored-static-address",
          !result && address.address.family == XNET_IPV4 && address.address.bytes[0] == 10 &&
              address.address.bytes[3] == 42 && address.prefix_bits == 24 && info.ipv4_method == XNET_CONFIG_STATIC,
          result);
    XNetDnsConfig dns = {};
    dns.size          = sizeof(dns);
    dns.version       = 1;
    result            = xapi_NetGetDnsConfig(&dns);
    check("restored-manual-dns",
          !result && dns.method == XNET_DNS_MANUAL && dns.server_count == 1 && dns.servers[0].bytes[0] == 10 &&
              dns.servers[0].bytes[3] == 3,
          result);
}

static void echo()
{
    XNetOpenDesc open = {
        sizeof(open), 1, XNET_IPV4, XNET_TCP, 0, 0, {0, 0}
    };
    XNetEndpoint host = {};
    host.port         = CONFIG_PROBE_PORT;
    xapi_NetParseAddress("10.0.2.2", &host.address);
    XNetHandle socket = 0;
    XNetResult result = xapi_NetOpen(&open, &socket);
    check("tcp-open", !result, result);
    result = xapi_NetConnect(socket, &host, &io);
    check("tcp-connect-after-restore", !result, result);
    static const char payload[] = "config\0boot";
    uint64_t          sent;
    result = xapi_NetSendAll(socket, payload, sizeof(payload), &io, &sent);
    check("tcp-send", !result && sent == sizeof(payload), result);
    char     data[sizeof(payload)];
    unsigned got = 0;
    while (got < sizeof(data))
    {
        result = xapi_NetReceive(socket, data + got, sizeof(data) - got, &io);
        if (result <= 0) break;
        got += unsigned(result);
    }
    check("tcp-echo-after-restore", got == sizeof(payload) && !memcmp(data, payload, sizeof(payload)), result);
    xapi_NetClose(socket);
}

static void raw_write_denied()
{
    static const char path[] = "/config/network/settings.0.conf";
    int64_t           fd     = (int64_t)enter_syscall(SYS_OPEN, (uint64_t)path, O_WRONLY | O_TRUNC, 0, 0, 0, 0);
    check("raw-file-write-denied-even-admin", fd == -EACCES, fd);
    if (fd >= 0) enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
    fd = (int64_t)enter_syscall(SYS_OPEN, (uint64_t) "/CONFIG/NETWORK/SETTINGS.0.CONF", O_WRONLY | O_TRUNC, 0, 0, 0, 0);
    check("uppercase-path-cannot-bypass-policy", fd == -EACCES || fd == -ENOENT, fd);
    if (fd >= 0) enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
    int64_t result =
        (int64_t)enter_syscall(SYS_RENAME, (uint64_t) "/config", (uint64_t) "/tmp/export-config", 0, 0, 0, 0);
    check("raw-ancestor-move-denied", result < 0, result);
    result = (int64_t)enter_syscall(SYS_LINK, (uint64_t) "/config/network/settings.0.conf",
                                    (uint64_t) "/tmp/profile-alias", 0, 0, 0, 0);
    check("raw-hardlink-export-denied", result < 0, result);
}

static void dhcp_profile(XNetSavedConfig *config)
{
    config->flags = XNET_SAVED_ENABLED;
    config->ipv4  = {sizeof(XNetInterfaceConfig), 1, 1, XNET_CONFIG_DHCP, {}, {}, 0, 0};
    config->dns   = {sizeof(XNetDnsConfig), 1, 1, XNET_DNS_AUTO, 0, 0, {}};
}

extern "C" int main(int, char **, char **)
{
    xapi_OutputSerial((char *)"XNET_CONFIG_RUNTIME START\n");
    wait_ready();
    auto             state = status();
    XNetCapabilities caps  = {};
    caps.size              = sizeof(caps);
    caps.version           = 1;
    XNetResult result      = xapi_NetGetCapabilities(&caps);
    check("saved-config-capability", !result && (caps.features & XNET_CAP_SAVED_CONFIG), result);

    if (CONFIG_PROBE_PHASE == 1)
    {
        auto config = saved();
        check("missing-is-disabled-template", !config.flags && !config.revision &&
                                                  config.ipv4.method == XNET_CONFIG_DHCP &&
                                                  config.dns.method == XNET_DNS_AUTO);
        check("missing-does-not-override-defaults", !state.load_result && !state.apply_result &&
                                                        !(state.flags & (XNET_CONFIG_ENABLED | XNET_CONFIG_APPLIED)));
        config.flags            = XNET_SAVED_ENABLED;
        config.ipv4.method      = XNET_CONFIG_STATIC;
        config.ipv4.prefix_bits = 24;
        xapi_NetParseAddress("10.0.2.42", &config.ipv4.address);
        xapi_NetParseAddress("10.0.2.2", &config.ipv4.gateway);
        config.dns.method       = XNET_DNS_MANUAL;
        config.dns.server_count = 1;
        xapi_NetParseAddress("10.0.2.3", &config.dns.servers[0]);
        result = xapi_NetSaveConfig(&config);
        check("save-static-without-applying", !result && runtime().ipv4_method == XNET_CONFIG_DHCP, result);
        check("save-stale-revision-rejected", xapi_NetSaveConfig(&config) == -ESTALE);
        check("first-revision", saved().revision == 1);
        raw_write_denied();
        echo();
        xapi_LiftPermissions(XUT_Visitor);
        config = saved();
        result = xapi_NetSaveConfig(&config);
        check("save-cs-permission", result == -EACCES, result);
        result = xapi_NetReloadConfig();
        check("reload-cs-permission", result == -EACCES, result);
    }
    else if (CONFIG_PROBE_PHASE == 2 || CONFIG_PROBE_PHASE == 4)
    {
        auto config = saved();
        check("static-boot-applied",
              state.revision == 1 && !state.load_result && !state.apply_result && (state.flags & XNET_CONFIG_APPLIED));
        check("boot-recovery-flag", bool(state.flags & XNET_CONFIG_RECOVERED) == (CONFIG_PROBE_PHASE == 4));
        check_static();
        echo();
        if (CONFIG_PROBE_PHASE == 2)
            dhcp_profile(&config);
        else
            config.flags = 0;
        result = xapi_NetSaveConfig(&config);
        check("save-does-not-touch-current-static", !result && runtime().ipv4_method == XNET_CONFIG_STATIC, result);
        config = saved();
        check("second-revision", config.revision == 2);
        if (CONFIG_PROBE_PHASE == 2)
        {
            result = xapi_NetReloadConfig();
            check("explicit-reload-applied", !result, result);
            wait_ready();
            check("explicit-dhcp-policy", runtime().ipv4_method == XNET_CONFIG_DHCP);
        }
        else
            check("disabled-tombstone-saved", !(config.flags & XNET_SAVED_ENABLED));
    }
    else if (CONFIG_PROBE_PHASE == 3 || CONFIG_PROBE_PHASE == 5)
    {
        auto config = saved();
        check("second-revision-restored", config.revision == 2 && state.revision == 2 && !state.load_result);
        bool enabled = CONFIG_PROBE_PHASE == 3;
        check("tombstone-prevents-old-static", bool(state.flags & XNET_CONFIG_ENABLED) == enabled &&
                                                   bool(state.flags & XNET_CONFIG_APPLIED) == enabled &&
                                                   runtime().ipv4_method == XNET_CONFIG_DHCP);
        XNetDnsConfig dns = {};
        dns.size          = sizeof(dns);
        dns.version       = 1;
        result            = xapi_NetGetDnsConfig(&dns);
        check("dhcp-auto-or-provider-default-dns", !result && dns.method == (enabled ? XNET_DNS_AUTO : XNET_DNS_MANUAL),
              result);
        echo();
    }
    else
    {
        check("corrupt-config-reported-without-apply", state.load_result == -EBADMSG &&
                                                           state.apply_result == XNET_CANCELLED &&
                                                           !(state.flags & XNET_CONFIG_APPLIED));
        auto config    = saved(-EBADMSG);
        config.size    = sizeof(config);
        config.version = 1;
        dhcp_profile(&config);
        config.revision = XNET_CONFIG_ANY_REVISION;
        result          = xapi_NetSaveConfig(&config);
        check("explicit-corruption-recovery", !result, result);
        config = saved();
        check("recovered-new-snapshot", config.revision == 1 && (config.flags & XNET_SAVED_ENABLED));
        result = xapi_NetReloadConfig();
        check("reload-after-force-recovery", !result, result);
        wait_ready();
        echo();
    }
    char message[120];
    snprintf(message, sizeof(message), "XNET_CONFIG_RUNTIME COMPLETE phase=%u failures=%u\n", CONFIG_PROBE_PHASE,
             failures);
    xapi_OutputSerial(message);
    return failures ? 1 : 0;
}
