// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <xnet.h>

static unsigned allocations;
static void    *allocate(size_t count, size_t size)
{
    void *p = std::calloc(count, size);
    if (p) ++allocations;
    return p;
}
static void release(void *p)
{
    if (p) --allocations;
    std::free(p);
}
#define LOCK_TCPIP_CORE()                                                                                              \
    do                                                                                                                 \
    {                                                                                                                  \
    } while (0)
#define UNLOCK_TCPIP_CORE()                                                                                            \
    do                                                                                                                 \
    {                                                                                                                  \
    } while (0)
#include <lwip/ip_addr.h>
#include <lwip/netif.h>
#include <lwip/prot/ip6.h>
#include <net/xnet_address.h>
#define LWIP_DNS_ADDRTYPE_IPV4 0
#define LWIP_DNS_ADDRTYPE_IPV6      1
#define LWIP_DNS_ADDRTYPE_IPV4_IPV6 2
#define LWIP_DNS_ADDRTYPE_IPV6_IPV4 3
static netif g_netif       = {};
static bool g_stack_ready = true;
static bool  native_network_ready()
{
    return true;
}
static void xj380_copy_ip6_to_bytes(const ip6_addr_t *address, uint8_t *out)
{
    ip6_addr_p_t packed;
    ip6_addr_copy_to_packed(packed, *address);
    memcpy(out, &packed, sizeof(packed));
}
static unsigned  requested_type;
static ip_addr_t answer;
static int  answer_mode;
static void (*pending_callback)(const char *, const ip_addr_t *, void *);
static void *pending_argument;
static int   xj380_err_to_errno(int)
{
    return -ENOMEM;
}
static err_t dns_gethostbyname_addrtype(const char *, ip_addr_t                                         *address,
                                        void (*callback)(const char *, const ip_addr_t *, void *), void *arg, int type)
{
    requested_type = unsigned(type);
    if (answer_mode == 1)
    {
        *address = answer;
        return ERR_OK;
    }
    if (answer_mode == 2) return ERR_MEM;
    pending_callback = callback;
    pending_argument = arg;
    return ERR_INPROGRESS;
}
#define calloc allocate
#define free   release
#include "xnet_dns_production.inc"

int main()
{
    void       *query = nullptr;
    XNetAddress address;
    assert(native_dns_start("late.invalid", XNET_IPV4, &query) == 0);
    assert(native_dns_poll(query, &address) == -EINPROGRESS);
    native_dns_release(query); // Caller timed out, closed, exited or cancelled.
    assert(allocations == 1);
    ip_addr_t ip = {};
    IP_ADDR4(&ip, 192, 0, 2, 1);
    pending_callback("late.invalid", &ip, pending_argument);
    assert(!allocations); // The callback owns the last reference.

    assert(native_dns_start("missing.invalid", XNET_IPV4, &query) == 0);
    pending_callback("missing.invalid", nullptr, pending_argument);
    assert(native_dns_poll(query, &address) == -ENOENT);
    native_dns_release(query);
    assert(!allocations);

    answer      = ip;
    answer_mode = 1;
    assert(native_dns_start("cached.invalid", XNET_IPV4, &query) == 0);
    assert(native_dns_poll(query, &address) == 0 && address.family == XNET_IPV4 && address.bytes[0] == 192);
    native_dns_release(query);
    assert(!allocations);
    answer_mode = 2;
    assert(native_dns_start("oom.invalid", XNET_IPV4, &query) == -ENOMEM && !allocations);
    XNetAddress ipv6;
    assert(!xnet_address::parse("2001:db8::53", &ipv6));
    XNetEndpoint endpoint = {};
    endpoint.address      = ipv6;
    u16_t port;
    assert(!native_endpoint_ip(&endpoint, &answer, &port));
    answer_mode = 1;
    assert(!native_dns_start("cached6.invalid", XNET_IPV6, &query));
    assert(requested_type == LWIP_DNS_ADDRTYPE_IPV6);
    assert(!native_dns_poll(query, &address) && !memcmp(&address, &ipv6, sizeof(ipv6)));
    native_dns_release(query);
    g_stack_ready = false;
    assert(!native_dns_start("auto6.invalid", 0, &query));
    assert(requested_type == LWIP_DNS_ADDRTYPE_IPV6_IPV4);
    native_dns_release(query);
    g_stack_ready = true;
    assert(!native_dns_start("auto4.invalid", 0, &query));
    assert(requested_type == LWIP_DNS_ADDRTYPE_IPV4_IPV6);
    native_dns_release(query);
    g_netif.num = 7; // Internal index 8 must still map to public logical scope 1.
    assert(!native_dns_start("fe80::2%1", XNET_IPV6, &query));
    assert(!native_dns_poll(query, &address) && address.scope_id == 1 && address.bytes[0] == 0xfe);
    native_dns_release(query);
    assert(native_dns_start("fe80::2%2", 0, &query) == -ENODEV);
    assert(native_dns_start("2001:db8::1%1", 0, &query) == -EINVAL);
    assert(native_dns_start("::ffff:192.0.2.1", 0, &query) == -EAFNOSUPPORT);
    assert(native_dns_start("2001:db8::1", XNET_IPV4, &query) == -EAFNOSUPPORT);
    assert(native_dns_start("192.0.2.1", XNET_IPV6, &query) == -EAFNOSUPPORT);
    assert(native_dns_start("bad::literal:!", 0, &query) == -EINVAL);
    assert(!allocations);
    answer_mode = 0;
    assert(!native_dns_start("late6.invalid", XNET_IPV6, &query));
    native_dns_release(query);
    assert(allocations == 1);
    pending_callback("late6.invalid", &answer, pending_argument);
    assert(!allocations);
}
