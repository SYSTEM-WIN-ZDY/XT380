// Optional live-test transport only. Keep DNS and end-to-end TLS identity intact
// while taking public HTTP/HTTPS TCP bytes through the host's allowlisted SNI relay.
#include "../user/xapi/include/xnet.h"
#include "../user/xapi/include/xposix/errno.h"

#ifndef BROWSER_FORMS_TLS_RELAY_PORT
#error "The optional TLS relay requires its ephemeral host port"
#endif

static_assert(BROWSER_FORMS_TLS_RELAY_PORT > 0 && BROWSER_FORMS_TLS_RELAY_PORT <= 65535,
              "TLS relay port must be a valid ephemeral TCP port");

extern "C" XNetResult __real_xapi_NetConnect(XNetHandle socket, const XNetEndpoint *peer,
                                             const XNetIoOptions *io);

static bool public_ipv4(const uint8_t *bytes)
{
    if (!bytes[0] || bytes[0] == 10 || bytes[0] == 127 || bytes[0] >= 224) return false;
    if (bytes[0] == 169 && bytes[1] == 254) return false;
    if (bytes[0] == 172 && bytes[1] >= 16 && bytes[1] <= 31) return false;
    if (bytes[0] == 192 && (bytes[1] == 168 || (bytes[1] == 0 && bytes[2] == 0))) return false;
    if (bytes[0] == 100 && bytes[1] >= 64 && bytes[1] <= 127) return false;
    return true;
}

extern "C" XNetResult __wrap_xapi_NetConnect(XNetHandle socket, const XNetEndpoint *peer,
                                             const XNetIoOptions *io)
{
    if (peer && (peer->port == 443 || peer->port == 80))
    {
        // An IPv6 socket cannot connect to the IPv4 host relay. Let the SDK's
        // normal alternate-family retry resolve the original hostname as IPv4.
        if (peer->address.family == XNET_IPV6 && (peer->address.bytes[0] & 0xe0) == 0x20)
            return -EAFNOSUPPORT;
        if (peer->address.family == XNET_IPV4 && public_ipv4(peer->address.bytes))
        {
            XNetEndpoint relay {};
            relay.address.family = XNET_IPV4;
            relay.address.bytes[0] = 10;
            relay.address.bytes[1] = 0;
            relay.address.bytes[2] = 2;
            relay.address.bytes[3] = 2;
            relay.port = BROWSER_FORMS_TLS_RELAY_PORT;
            return __real_xapi_NetConnect(socket, &relay, io);
        }
    }
    // The local HTTP fixtures and all private/local TLS endpoints are untouched.
    return __real_xapi_NetConnect(socket, peer, io);
}
