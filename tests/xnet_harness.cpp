// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/kernel/net/xnet.cpp"
#include <platform.h>
#include <atomic>
#include <string>
#include <thread>
#include <xnet.h>
#include <xnet_dns.h>
#include <xnet_manager.h>
#include "../OpenXJ380/kmod/wifi/control.h"

int write_serial_fmt(const char *, ...)
{
    return 0;
}

thread_local unsigned spin_depth;
static thread_local bool forbid_calloc;
extern "C" void *__real_calloc(size_t count, size_t bytes);
extern "C" void *__wrap_calloc(size_t count, size_t bytes)
{
    assert(!forbid_calloc);
    return __real_calloc(count, bytes);
}
bool     allow_settings, pending_signal, fail_copy, referenced, writable = true;
void (*copy_hook)();
void (*sleep_hook)();
static void (*wait_registration_hook)();
static bool fail_wait_allocation;
page_directory_t image, other_image;
Process          process{&image}, other_process{&other_image};
Task             application{&process}, other_task{&other_process};
tcb_t            current = &application;
uint64_t         clock_ns;
unsigned         backend_open, backend_closed, dns_live, config_calls;
unsigned         backend_queries;
bool             pending_connect, fail_connect_backend, receive_available, receive_eof;
int              datagram_bytes = -1;
uint64_t         connect_ready_at;
XNetHandle       active_handle, active_cancel;
unsigned         mock_address_count = 1;
uint32_t         interface_flags = XNET_STACK_READY | XNET_LINK_UP | XNET_ADDRESS_READY;
XNetSavedConfig  saved_fixture;
unsigned         settings_reads, settings_writes;
int              settings_read_error, settings_apply_error;

// The kernel boundary runs here with a storage adapter; the production VFS
// store is independently exercised byte-for-byte by test_xnet_settings.py.
int xnet_settings_read(XNetSavedConfig *out)
{
    assert(!spin_depth);
    ++settings_reads;
    if (settings_read_error) return settings_read_error;
    *out = saved_fixture;
    out->size = sizeof(*out); out->version = 1;
    if (!out->ipv4.size) out->ipv4 = {sizeof(XNetInterfaceConfig), 1, 1, XNET_CONFIG_DHCP, {}, {}, 0, 0};
    if (!out->dns.size) out->dns = {sizeof(XNetDnsConfig), 1, 1, XNET_DNS_AUTO, 0, 0, {}};
    return 0;
}
int xnet_settings_validate(const XNetSavedConfig &value)
{
    return value.reserved || value.reserved64[0] || value.reserved64[1] ? -EINVAL : 0;
}
int xnet_settings_save(const XNetSavedConfig &value)
{
    assert(!spin_depth);
    if (value.revision != saved_fixture.revision) return -ESTALE;
    ++settings_writes;
    saved_fixture = value;
    ++saved_fixture.revision;
    return 0;
}

tcb_t get_current_task()
{
    return current;
}
uint64_t nanoTime()
{
    return clock_ns;
}
uint64_t bootNanoTime()
{
    return clock_ns;
}
void scheduler_sleep_ns(uint64_t amount)
{
    assert(!spin_depth);
    clock_ns += amount;
    if (sleep_hook)
    {
        auto hook  = sleep_hook;
        sleep_hook = nullptr;
        hook();
    }
    pump();
}
int futex_wait_kernel(uint32_t *word, uint32_t expected, uint64_t deadline)
{
    assert(!spin_depth);
    if (fail_wait_allocation)
    {
        fail_wait_allocation = false;
        return -ENOMEM;
    }
    if (wait_registration_hook)
    {
        auto hook              = wait_registration_hook;
        wait_registration_hook = nullptr;
        hook();
    }
    if (__atomic_load_n(word, __ATOMIC_ACQUIRE) != expected) return -EAGAIN;
    while (__atomic_load_n(word, __ATOMIC_ACQUIRE) == expected)
    {
        if (pending_signal) return -EINTR;
        if (nanoTime() >= deadline) return -ETIMEDOUT;
        scheduler_sleep_ns(1000000ULL);
    }
    return 0;
}
void futex_notify_kernel(uint32_t *word)
{
    assert(!spin_depth);
    __atomic_add_fetch(word, 1U, __ATOMIC_RELEASE);
}
void futex_notify_kernel_reschedule(uint32_t *word) { futex_notify_kernel(word); }
extern "C" uint64_t enter_syscall(uint64_t number, uint64_t request, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
    assert(number == XAPI_NET);
    return uint64_t(xnet_syscall(request));
}
struct Connection
{
    XNetOpenDesc desc;
    uint32_t     state;
};
struct Dns
{
    unsigned polls;
};
int mock_open(const XNetOpenDesc *desc, void **out)
{
    assert(!spin_depth);
    if (desc->family != XNET_IPV4) return -EAFNOSUPPORT;
    auto *c = new Connection{*desc, XNET_CREATED};
    *out    = c;
    ++backend_open;
    return 0;
}
void mock_close(void *p)
{
    assert(!spin_depth);
    delete static_cast<Connection *>(p);
    ++backend_closed;
}
int mock_bind(void *p, const XNetEndpoint *)
{
    static_cast<Connection *>(p)->state = XNET_BOUND;
    return 0;
}
int mock_listen(void *p, uint32_t)
{
    static_cast<Connection *>(p)->state = XNET_LISTENING;
    return 0;
}
int mock_accept(void *p, void **out, XNetEndpoint *peer)
{
    if (!receive_available) return -EAGAIN;
    receive_available = false;
    mock_open(&static_cast<Connection *>(p)->desc, out);
    static_cast<Connection *>(*out)->state = XNET_CONNECTED;
    *peer                                  = {};
    peer->address.family                   = XNET_IPV4;
    peer->port                             = 44;
    return 0;
}
int mock_connect(void *p, const XNetEndpoint *)
{
    auto *c  = static_cast<Connection *>(p);
    c->state = pending_connect ? XNET_CONNECTING : XNET_CONNECTED;
    return pending_connect ? -EINPROGRESS : 0;
}
int mock_shutdown(void *, uint32_t)
{
    return 0;
}
int mock_query(void *p, XNetSocketInfo *info)
{
    assert(!spin_depth);
    ++backend_queries;
    auto *c = static_cast<Connection *>(p);
    if (c->state == XNET_CONNECTING && clock_ns >= connect_ready_at)
        c->state = fail_connect_backend ? XNET_FAILED : XNET_CONNECTED;
    info->state             = c->state;
    info->events            = c->state == XNET_CONNECTED ? XNET_CONNECTION_READY | XNET_WRITABLE
                              : c->state == XNET_FAILED  ? XNET_ERROR
                                                         : 0;
    info->connection_result = c->state == XNET_CONNECTING ? -EINPROGRESS : c->state == XNET_FAILED ? -ECONNREFUSED : 0;
    if (receive_available || receive_eof || datagram_bytes >= 0) info->events |= XNET_READABLE;
    return 0;
}
int64_t mock_send(void *p, const void *, uint32_t bytes, const XNetEndpoint *)
{
    assert(!spin_depth);
    if (static_cast<Connection *>(p)->desc.transport == XNET_UDP) return bytes > 1472 ? -EMSGSIZE : int64_t(bytes);
    return bytes > 3 ? 3 : bytes;
}
int64_t mock_receive(void *p, void *buffer, uint32_t capacity, XNetDatagramInfo *info)
{
    assert(!spin_depth);
    if (static_cast<Connection *>(p)->desc.transport == XNET_UDP)
    {
        if (datagram_bytes < 0) return -EAGAIN;
        info->original_bytes        = datagram_bytes;
        info->source.address.family = XNET_IPV4;
        info->source.port           = 53;
        uint32_t bytes              = uint32_t(datagram_bytes) < capacity ? uint32_t(datagram_bytes) : capacity;
        if (bytes < unsigned(datagram_bytes)) info->flags |= XNET_DATAGRAM_TRUNCATED;
        std::memset(buffer, 'u', bytes);
        datagram_bytes = -1;
        return bytes;
    }
    if (receive_available)
    {
        receive_available = false;
        uint32_t bytes    = capacity < 3 ? capacity : 3;
        std::memcpy(buffer, "abc", bytes);
        return bytes;
    }
    return receive_eof ? 0 : -EAGAIN;
}
int mock_tcp(void *, XNetTcpOptions *, bool)
{
    return 0;
}
int mock_udp(void *, XNetUdpOptions *, bool)
{
    return 0;
}
int mock_dns_start(const char *host, uint32_t family, void **out)
{
    assert(!spin_depth);
    assert(std::string(host) == "example.test");
    if (family == XNET_IPV6) return -EAFNOSUPPORT;
    *out = new Dns{};
    ++dns_live;
    return 0;
}
int mock_dns_poll(void *p, XNetAddress *address)
{
    assert(!spin_depth);
    if (++static_cast<Dns *>(p)->polls < 4) return -EINPROGRESS;
    *address          = {};
    address->family   = XNET_IPV4;
    address->bytes[0] = 192;
    address->bytes[1] = 0;
    address->bytes[2] = 2;
    address->bytes[3] = 1;
    return 0;
}
void mock_dns_release(void *p)
{
    assert(!spin_depth);
    delete static_cast<Dns *>(p);
    --dns_live;
}
int mock_interface(XNetInterfaceInfo *info, XNetInterfaceAddress *addresses, uint32_t *n, XNetDnsConfig *dns)
{
    assert(!spin_depth);
    *info              = {};
    info->size         = sizeof(*info);
    info->version      = 1;
    info->interface_id = 1;
    info->flags        = interface_flags;
    *dns               = {};
    dns->size          = sizeof(*dns);
    dns->version       = 1;
    dns->interface_id  = 1;
    uint32_t capacity  = *n;
    *n                 = mock_address_count;
    for (unsigned i = 0; i < capacity && i < mock_address_count; ++i)
    {
        addresses[i]                = {};
        addresses[i].address.family = i ? XNET_IPV6 : XNET_IPV4;
        addresses[i].prefix_bits    = i ? 64 : 24;
        if (i)
        {
            addresses[i].address.bytes[0]  = 0xfd;
            addresses[i].address.bytes[15] = uint8_t(i);
        }
    }
    return 0;
}
int mock_apply(const XNetInterfaceConfig *)
{
    ++config_calls;
    if (settings_apply_error) return settings_apply_error;
    interface_flags ^= XNET_LINK_UP;
    return 0;
}
int mock_apply_dns(const XNetDnsConfig *)
{
    ++config_calls;
    return 0;
}

static XNetWifiStatus radio;
static unsigned radio_actions;

static void test_wifi_boundary()
{
    XNetWifiStatus status = {};
    status.size = sizeof(status);
    status.version = XNET_ABI_VERSION;
    assert(xapi_NetWifiGetStatus(&status) == -ENODEV);
    const XNetWifiProvider wlan = {
        sizeof(wlan), XNET_ABI_VERSION,
        [](XNetWifiStatus *out) { *out = radio; return 0; },
        [] { ++radio_actions; return 0; },
        [](const XNetWifiConnectDesc *request) {
            XNetWifiAccessPoint target = {};
            int result = wifi::select_target(radio, *request, target);
            if (!result) { radio.target = target; ++radio_actions; }
            return result;
        },
        [] { ++radio_actions; return 0; },
    };
    assert(!xnet_register_wifi_provider(&wlan));
    assert(xnet_register_wifi_provider(&wlan) == -EEXIST);
    radio.size = sizeof(radio);
    radio.version = XNET_ABI_VERSION;
    radio.state = XNET_WIFI_IDLE;
    radio.scan_generation = 3;
    radio.count = 2;
    for (unsigned i = 0; i < radio.count; ++i)
    {
        radio.points[i].bssid[5] = i + 1;
        radio.points[i].ssid[0] = 'A';
        radio.points[i].ssid_bytes = radio.points[i].connectable = 1;
    }

    allow_settings = false;
    assert(!xapi_NetWifiGetStatus(&status) && status.count == 2 && status.scan_generation == 3);
    assert(status.points[1].ssid[0] == 'A' && status.points[1].bssid[5] == 2);
    XNetWifiConnectDesc request = {};
    request.size = sizeof(request);
    request.version = XNET_ABI_VERSION;
    request.scan_generation = status.scan_generation;
    memcpy(request.bssid, status.points[1].bssid, sizeof(request.bssid));
    request.password_bytes = 8;
    memcpy(request.password, "test key", request.password_bytes);
    assert(xapi_NetWifiConnect(&request) == -EACCES);
    assert(xapi_NetWifiScan() == -EACCES && xapi_NetWifiDisconnect() == -EACCES && !radio_actions);

    allow_settings = true;
    ++radio.scan_generation;
    assert(xapi_NetWifiConnect(&request) == -ESTALE && !radio_actions);
    request.scan_generation = radio.scan_generation;
    request.password_bytes = 7;
    assert(xapi_NetWifiConnect(&request) == -EINVAL && !radio_actions);
    request.password_bytes = 8;
    writable = false;
    assert(xapi_NetWifiGetStatus(&status) == -EFAULT);
    writable = true;
    const uint64_t before_clock = clock_ns, before_turn = turn;
    const unsigned before_actions = radio_actions;
    Job *const before_jobs = jobs;
    forbid_calloc = true;
    assert(!xapi_NetWifiConnect(&request) && radio_actions == 1 && radio.target.bssid[5] == 2);
    forbid_calloc = false;
    assert(clock_ns == before_clock && turn == before_turn && jobs == before_jobs &&
           radio_actions == before_actions + 1);
    assert(!xapi_NetWifiScan() && !xapi_NetWifiDisconnect() && radio_actions == 3);
    allow_settings = false;
}

static void test_saved_boundary()
{
    XNetSavedConfig saved = {}; saved.size = sizeof(saved); saved.version = 1;
    allow_settings = false;
    assert(!xapi_NetGetSavedConfig(&saved) && saved.revision == 0);
    unsigned writes = settings_writes;
    assert(xapi_NetSaveConfig(&saved) == -EACCES && settings_writes == writes);
    assert(xapi_NetReloadConfig() == -EACCES);
    allow_settings = true;
    saved.flags = XNET_SAVED_ENABLED;
    assert(!xapi_NetSaveConfig(&saved) && settings_writes == writes + 1);
    assert(xapi_NetSaveConfig(&saved) == -ESTALE);
    assert(!xapi_NetGetSavedConfig(&saved) && saved.revision == 1);
    saved.reserved64[1] = 1;
    assert(xapi_NetSaveConfig(&saved) == -EINVAL && settings_writes == writes + 1);
    saved.reserved64[1] = 0;
    unsigned calls = config_calls;
    assert(!xapi_NetReloadConfig() && config_calls == calls + 2);
    XNetConfigStatus status = {}; status.size = sizeof(status); status.version = 1;
    assert(!xapi_NetGetConfigStatus(&status) && status.revision == 1 &&
           status.flags == (XNET_CONFIG_DONE | XNET_CONFIG_ENABLED | XNET_CONFIG_APPLIED));
    settings_read_error = -EBADMSG; calls = config_calls;
    assert(xapi_NetReloadConfig() == -EBADMSG && config_calls == calls);
    assert(!xapi_NetGetConfigStatus(&status) && status.load_result == -EBADMSG &&
           !(status.flags & XNET_CONFIG_APPLIED));
    settings_read_error = 0; settings_apply_error = -ENETDOWN;
    assert(xapi_NetReloadConfig() == -ENETDOWN && config_calls == calls + 1);
    assert(!xapi_NetGetConfigStatus(&status) && status.apply_result == -ENETDOWN &&
           !(status.flags & XNET_CONFIG_APPLIED));
    settings_apply_error = 0;
    saved.flags = 0;
    assert(!xapi_NetSaveConfig(&saved)); calls = config_calls;
    assert(!xapi_NetReloadConfig() && calls == config_calls);
    allow_settings = false;
    assert(!xapi_NetGetSavedConfig(&saved) && saved.revision == 2);
}
XNetProvider mock_provider = {sizeof(XNetProvider),
                              1,
                              XNET_CAP_IPV4 | XNET_CAP_TCP | XNET_CAP_UDP | XNET_CAP_DNS,
                              mock_open,
                              mock_close,
                              mock_bind,
                              mock_listen,
                              mock_accept,
                              mock_connect,
                              mock_shutdown,
                              mock_query,
                              mock_send,
                              mock_receive,
                              mock_tcp,
                              mock_udp,
                              mock_dns_start,
                              mock_dns_poll,
                              mock_dns_release,
                              mock_interface,
                              mock_apply,
                              mock_apply_dns};

XNetHandle open_socket(uint32_t transport = XNET_TCP)
{
    XNetOpenDesc desc = {
        sizeof(desc), 1, XNET_IPV4, transport, 0, 0, {0, 0}
    };
    XNetHandle socket = 0;
    assert(xapi_NetOpen(&desc, &socket) == 0 && socket);
    return socket;
}
XNetEndpoint endpoint()
{
    XNetEndpoint p     = {};
    p.address.family   = XNET_IPV4;
    p.address.bytes[0] = 192;
    p.address.bytes[2] = 2;
    p.address.bytes[3] = 1;
    p.port             = 80;
    return p;
}
XNetSocketInfo status(XNetHandle socket)
{
    XNetSocketInfo s = {};
    s.size           = sizeof(s);
    s.version        = 1;
    assert(xapi_NetQuery(socket, &s) == 0);
    return s;
}
void close_socket(XNetHandle socket)
{
    assert(xapi_NetClose(socket) == 0);
    pump();
}
void signal_cancel()
{
    assert(xapi_NetSignalCancel(active_cancel) == 0);
}
void close_during_wait()
{
    close_socket(active_handle);
}
void overlap_receive()
{
    char data[3];
    assert(xapi_NetReceive(active_handle, data, 3, nullptr) == -EBUSY);
    assert(xapi_NetSend(active_handle, "hello", 5, nullptr) == 3);
    receive_available = true;
}
void receive_copy_hook()
{
    // Runs during final output copy, with a completed receive still pinned.
    assert(xapi_NetClose(active_handle) == 0);
}
void arrange_copy_close()
{
    receive_available = true;
    copy_hook         = receive_copy_hook;
}
void interrupt_wait()
{
    pending_signal = true;
}

static void check_immediate_wait(XNetCall &call, int64_t expected)
{
    const uint64_t before_clock = clock_ns, before_turn = turn;
    const unsigned before_queries = backend_queries;
    Job *const before_jobs = jobs;
    forbid_calloc = true;
    const int64_t result = xnet_syscall(uint64_t(&call));
    forbid_calloc = false;
    assert(result == expected);
    assert(clock_ns == before_clock && turn == before_turn && jobs == before_jobs);
    assert(backend_queries == before_queries && !spin_depth);
}

static void change_image_during_copy()
{
    process.pagedir = &other_image;
}

static void release_process_during_copy()
{
    xnet_process_release(&process);
}

static void test_immediate_cancellation_query()
{
    pump();
    XNetCall call = {};
    call.size = sizeof(call);
    call.version = XNET_ABI_VERSION;
    call.operation = XNET_OP_WAIT;
    call.io = {sizeof(call.io), XNET_ABI_VERSION, 0, 0, 0};
    check_immediate_wait(call, 0);
    worker_state = 0;
    check_immediate_wait(call, -ENODEV);
    worker_state = 2;
    fail_copy = true;
    check_immediate_wait(call, -EFAULT);
    fail_copy = false;

    for (unsigned field = 0; field < 6; ++field)
    {
        XNetCall malformed = call;
        switch (field)
        {
        case 0: --malformed.size; break;
        case 1: ++malformed.version; break;
        case 2: malformed.flags = 1; break;
        case 3: --malformed.io.size; break;
        case 4: ++malformed.io.version; break;
        case 5: malformed.io.reserved = 1; break;
        }
        check_immediate_wait(malformed, -EINVAL);
    }

    XNetHandle token = 0;
    assert(!xapi_NetCreateCancel(&token));
    pump();
    call.io.cancel = token;
    Object *const slot = find_locked(&process, &image, token);
    assert(slot && slot->kind == Cancel);
    const unsigned refs = slot->refs;
    check_immediate_wait(call, 0);
    assert(slot->refs == refs);

    current = &other_task;
    check_immediate_wait(call, -EBADF);
    other_process.pagedir = &image;
    check_immediate_wait(call, -EBADF);
    other_process.pagedir = &other_image;
    current = &application;
    process.pagedir = &other_image;
    check_immediate_wait(call, -EBADF);
    process.pagedir = &image;
    copy_hook = change_image_during_copy;
    check_immediate_wait(call, XNET_CANCELLED);
    process.pagedir = &image;

    pending_signal = true;
    check_immediate_wait(call, -EINTR);
    XNetCall invalid = call;
    invalid.io.cancel = ~uint64_t(0);
    check_immediate_wait(invalid, -EBADF);
    invalid.flags = 1;
    check_immediate_wait(invalid, -EINVAL);
    pending_signal = false;

    XNetHandle socket = open_socket();
    invalid = call;
    invalid.io.cancel = socket;
    check_immediate_wait(invalid, -EBADF);
    close_socket(socket);
    assert(!xapi_NetSignalCancel(token));
    pump();
    check_immediate_wait(call, XNET_CANCELLED);
    assert(slot->refs == refs);
    close_socket(token);
    check_immediate_wait(call, -EBADF);
    XNetHandle replacement = 0;
    assert(!xapi_NetCreateCancel(&replacement) && replacement != token);
    assert(find_locked(&process, &image, replacement) == slot);
    check_immediate_wait(call, -EBADF);
    call.io.cancel = replacement;
    check_immediate_wait(call, 0);
    close_socket(replacement);

    // Reads race the real signal/close operations and registry-slot reuse. A
    // query owns no pointer after unlocking, so reclamation need not wait for it.
    assert(!xapi_NetCreateCancel(&token));
    call.io.cancel = token;
    std::atomic<unsigned> observed{0};
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        forbid_calloc = true;
        while (!stop.load(std::memory_order_acquire))
        {
            int64_t result = xnet_syscall(uint64_t(&call));
            assert(result == 0 || result == XNET_CANCELLED || result == -EBADF);
            observed.fetch_or(result == 0 ? 1U : result == XNET_CANCELLED ? 2U : 4U, std::memory_order_release);
        }
        forbid_calloc = false;
    });
    auto await_observation = [&](unsigned bit) {
        for (unsigned i = 0; !(observed.load(std::memory_order_acquire) & bit) && i < 1000000; ++i)
            std::this_thread::yield();
        assert(observed.load(std::memory_order_acquire) & bit);
    };
    await_observation(1);
    assert(!xapi_NetSignalCancel(token));
    await_observation(2);
    close_socket(token);
    await_observation(4);
    assert(!xapi_NetCreateCancel(&replacement) && replacement != token);
    for (unsigned i = 0; i < 100; ++i) std::this_thread::yield();
    stop.store(true, std::memory_order_release);
    reader.join();
    assert(observed.load() == 7);
    close_socket(replacement);

    assert(!xapi_NetCreateCancel(&token));
    call.io.cancel = token;
    copy_hook = release_process_during_copy;
    check_immediate_wait(call, -EBADF);
    pump();

    // Waiting for a watched object or a nonzero timeout must still use the
    // worker: the immediate path is deliberately limited to cancellation reads.
    assert(!xapi_NetCreateCancel(&token));
    XNetWaitItem item = {sizeof(item), XNET_ABI_VERSION, token, XNET_DONE, 0, 0};
    uint64_t before_clock = clock_ns;
    assert(!xapi_NetWaitMany(&item, 1, nullptr) && clock_ns > before_clock);
    XNetIoOptions delay = {sizeof(delay), XNET_ABI_VERSION, 3, 0, 0};
    before_clock = clock_ns;
    assert(!xapi_NetWaitMany(nullptr, 0, &delay) && clock_ns - before_clock >= 3000000);
    close_socket(token);
    pump();
}

static void test_completion_wait()
{
    XNetCapabilities caps = {};
    caps.size              = sizeof(caps);
    caps.version           = XNET_ABI_VERSION;

    // Finish just before the caller registers. The generation comparison
    // should observe completion immediately, without a fallback sleep.
    uint32_t submitted = worker_generation;
    uint64_t before    = clock_ns;
    wait_registration_hook = pump;
    assert(xapi_NetGetCapabilities(&caps) == 0);
    assert(!wait_registration_hook && clock_ns == before && worker_generation == submitted + 1);

    fail_wait_allocation = true;
    assert(xapi_NetGetCapabilities(&caps) == 0);
    assert(!fail_wait_allocation && clock_ns > before);
}

int main()
{
    assert(xnet_init() == 0);
    XNetCapabilities caps = {};
    caps.size             = sizeof(caps);
    caps.version          = 1;
    assert(xapi_NetGetCapabilities(&caps) == 0 && !caps.backend_present);
    assert(xnet_register_provider(&mock_provider) == 0);
    assert(xnet_register_provider(&mock_provider) == -EEXIST);
    assert(xapi_NetGetCapabilities(&caps) == 0 && caps.backend_present && !(caps.features & XNET_CAP_IPV6));
    assert(caps.max_transfer_bytes == XNET_MAX_TRANSFER_BYTES);
    test_completion_wait();
    test_immediate_cancellation_query();
    test_wifi_boundary();

    for (const char *text : {"0.0.0.0", "192.0.2.1", "255.255.255.255", "::", "::1", "2001:db8::1", "fe80::1234%1",
                             "::ffff:192.0.2.1", "1:2:3:4:5:6:7:8"})
    {
        XNetAddress a, b;
        char        formatted[64];
        assert(xapi_NetParseAddress(text, &a) == 0);
        assert(xapi_NetFormatAddress(&a, formatted, sizeof(formatted)) == 0);
        assert(xapi_NetParseAddress(formatted, &b) == 0 && !std::memcmp(&a, &b, sizeof(a)));
        char short_buffer[2] = {'!', '!'};
        assert(xapi_NetFormatAddress(&a, short_buffer, 1) == -ENOBUFS && short_buffer[0] == '!');
    }
    for (const char *text :
         {"", "1.2.3", "1..2.3", ".1.2.3", "1.2.3.", "256.2.3.4", "1.2.3.4x", "1:2:3", "1::2::3", ":::1",
          "1:2:3:4:5:6:7:8::", "fe80::1%0", "fe80::1%4294967296", "[::1]", "1:2:3:4:5:6:7:8:"})
    {
        XNetAddress untouched = {}, a = {};
        assert(xapi_NetParseAddress(text, &a) == -EINVAL && !std::memcmp(&a, &untouched, sizeof(a)));
    }
    auto          p       = endpoint();
    XNetIoOptions timeout = {sizeof(timeout), 1, 3, 0, 0};
    XNetIoOptions forever = {sizeof(forever), 1, -1, 0, 0};
    XNetHandle    h       = open_socket();
    pending_connect       = true;
    connect_ready_at      = clock_ns + 3000000;
    assert(xapi_NetConnect(h, &p, nullptr) == -EINPROGRESS);
    XNetWaitItem item = {sizeof(item), 1, h, XNET_CONNECTION_READY, 0, 380};
    assert(xapi_NetWaitMany(&item, 1, &forever) == 1 && item.tag == 380);
    assert(status(h).state == XNET_CONNECTED);
    uint64_t sent = 0;
    assert(xapi_NetSendAll(h, "hello world", 11, nullptr, &sent) == 0 && sent == 11);
    char buffer[16]   = {};
    receive_available = true;
    assert(xapi_NetReceive(h, buffer, sizeof(buffer), nullptr) == 3 && std::string(buffer, 3) == "abc");
    assert(xapi_NetReceive(h, buffer, sizeof(buffer), nullptr) == -EAGAIN);
    assert(xapi_NetReceive(h, buffer, sizeof(buffer), &timeout) == -ETIMEDOUT);
    receive_eof = true;
    assert(xapi_NetReceive(h, buffer, sizeof(buffer), nullptr) == 0);
    receive_eof   = false;
    active_handle = h;
    sleep_hook    = overlap_receive;
    assert(xapi_NetReceive(h, buffer, sizeof(buffer), &forever) == 3);
    close_socket(h);
    assert(xapi_NetSend(h, buffer, 3, nullptr) == -EBADF);

    h                = open_socket();
    connect_ready_at = clock_ns + 100000000;
    assert(xapi_NetConnect(h, &p, &timeout) == -ETIMEDOUT);
    assert(status(h).state == XNET_FAILED && status(h).connection_result == -ETIMEDOUT);
    close_socket(h);
    h                    = open_socket();
    fail_connect_backend = true;
    connect_ready_at     = clock_ns + 1000000;
    assert(xapi_NetConnect(h, &p, &forever) == -ECONNREFUSED);
    assert(status(h).connection_result == -ECONNREFUSED);
    close_socket(h);
    fail_connect_backend = pending_connect = false;

    h = open_socket();
    assert(xapi_NetConnect(h, &p, nullptr) == 0);
    assert(xapi_NetCreateCancel(&active_cancel) == 0);
    forever.cancel = active_cancel;
    sleep_hook     = signal_cancel;
    assert(xapi_NetReceive(h, buffer, sizeof(buffer), &forever) == XNET_CANCELLED);
    assert(xapi_NetWaitMany(&item, 1, &forever) == XNET_CANCELLED);
    close_socket(active_cancel);
    forever.cancel = 0;
    active_handle  = h;
    sleep_hook     = close_during_wait;
    assert(xapi_NetReceive(h, buffer, sizeof(buffer), &forever) == XNET_CANCELLED);
    pump();
    assert(xapi_NetWaitMany(&item, 1, nullptr) == 1 && item.ready == XNET_INVALID);

    h                         = open_socket(XNET_UDP);
    XNetDatagramInfo datagram = {};
    datagram.size             = sizeof(datagram);
    datagram.version          = 1;
    datagram_bytes            = 0;
    assert(xapi_NetReceiveFrom(h, buffer, sizeof(buffer), &datagram, nullptr) == 0 && !datagram.flags);
    datagram_bytes = 100;
    assert(xapi_NetReceiveFrom(h, buffer, 3, &datagram, nullptr) == 3);
    assert(datagram.original_bytes == 100 && datagram.flags == XNET_DATAGRAM_TRUNCATED && datagram.source.port == 53);
    datagram_bytes = 9;
    assert(xapi_NetReceiveFrom(h, nullptr, 0, &datagram, nullptr) == 0 && datagram.flags == XNET_DATAGRAM_TRUNCATED);
    assert(xapi_NetSendTo(h, &p, nullptr, 0, nullptr) == 0);
    assert(xapi_NetSendAll(h, "abc", 3, nullptr, &sent) == -EPROTOTYPE);
    close_socket(h);

    XNetResolveDesc resolver = {
        sizeof(resolver), 1, "example.test", XNET_IPV4, 0, 443, 0, 100, 0, {0, 0}
    };
    XNetHandle query;
    assert(xapi_NetResolveStart(&resolver, &query) == 0);
    uint32_t required = 0;
    assert(xapi_NetResolveGetResult(query, nullptr, 0, &required) == -EINPROGRESS);
    item = {sizeof(item), 1, query, XNET_DONE, 0, 19};
    assert(xapi_NetWaitMany(&item, 1, &forever) == 1);
    assert(xapi_NetResolveGetResult(query, nullptr, 0, &required) == 0 && required == 1);
    XNetEndpoint resolved;
    assert(xapi_NetResolveGetResult(query, &resolved, 1, &required) == 0 && resolved.port == 443);
    assert(xapi_NetResolveGetResult(query, &resolved, 1, &required) == 0 && resolved.address.bytes[0] == 192);
    close_socket(query);
    assert(xapi_NetResolveStart(&resolver, &query) == 0);
    close_socket(query);
    assert(dns_live == 0);

    XNetHandle watch;
    assert(xapi_NetWatchCreate(0, &watch) == 0);
    XNetInterfaceConfig config = {};
    config.size                = sizeof(config);
    config.version             = 1;
    config.method              = XNET_CONFIG_DHCP;
    assert(xapi_NetApplyInterfaceConfig(&config) == -EACCES && config_calls == 0);
    allow_settings = true;
    assert(xapi_NetApplyInterfaceConfig(&config) == 0 && config_calls == 1);
    XNetChange change = {sizeof(change), 1, 0, 0, 0};
    assert(xapi_NetWatchRead(watch, &change) == 0 && change.generation > 1);
    assert(xapi_NetWatchRead(watch, &change) == -EAGAIN);
    close_socket(watch);
    assert(xapi_NetEnumInterfaces(nullptr, 0, &required) == 0 && required == 1);
    XNetInterfaceId id = 0;
    assert(xapi_NetEnumInterfaces(&id, 1, &required) == 0 && id == 1);
    XNetInterfaceAddress address;
    assert(xapi_NetGetInterfaceAddresses(0, &address, 1, &required) == 0 && required == 1 && address.prefix_bits == 24);
    assert(!xapi_NetWatchCreate(0, &watch));
    mock_address_count = 5;
    assert(!xapi_NetGetInterfaceAddresses(0, nullptr, 0, &required) && required == 5);
    XNetInterfaceAddress dual_stack[5];
    assert(xapi_NetGetInterfaceAddresses(0, dual_stack, 4, &required) == -ENOBUFS && required == 5);
    assert(!xapi_NetGetInterfaceAddresses(0, dual_stack, 5, &required) && required == 5);
    assert(dual_stack[0].address.family == XNET_IPV4 && dual_stack[4].address.family == XNET_IPV6 &&
           dual_stack[4].address.bytes[15] == 4);
    assert(!xapi_NetWatchRead(watch, &change));
    close_socket(watch);
    mock_address_count = 1;

    h       = open_socket();
    current = &other_task;
    assert(xapi_NetClose(h) == -EBADF);
    current = &application;
    test_saved_boundary();
    xnet_process_release(&process);
    process.pagedir = &other_image;
    assert(xapi_NetClose(h) == -EBADF);
    pump();
    process.pagedir = &image;

    h = open_socket();
    assert(xapi_NetConnect(h, &p, nullptr) == 0);
    active_handle = h;
    sleep_hook    = interrupt_wait;
    assert(xapi_NetReceive(h, buffer, sizeof(buffer), &forever) == -EINTR);
    pending_signal = false;
    pump();
    receive_available = true;
    assert(xapi_NetReceive(h, buffer, sizeof(buffer), nullptr) == 3);
    static uint8_t bulk[XNET_MAX_TRANSFER_BYTES + 1];
    assert(xapi_NetSend(h, bulk, XNET_MAX_TRANSFER_BYTES, nullptr) == 3);
    assert(xapi_NetSend(h, bulk, sizeof(bulk), nullptr) == -EMSGSIZE);
    close_socket(h);
    h = open_socket();
    assert(xapi_NetConnect(h, &p, nullptr) == 0);
    active_handle = h;
    sleep_hook    = arrange_copy_close;
    assert(xapi_NetReceive(h, buffer, sizeof(buffer), &forever) == 3);
    assert(!std::memcmp(buffer, "abc", 3));
    pump();
    // A syscall output buffer must be writable before a resource is created.
    writable          = false;
    XNetOpenDesc desc = {
        sizeof(desc), 1, XNET_IPV4, XNET_TCP, 0, 0, {0, 0}
    };
    assert(xapi_NetOpen(&desc, &h) == -EFAULT);
    writable = true;
    xnet_process_release(&process);
    auto *orphan = static_cast<Job *>(std::calloc(1, sizeof(Job)));
    orphan->owner = &application;
    orphan->phase = Building;
    spin_lock(&registry_lock);
    orphan->next = jobs;
    jobs = orphan;
    spin_unlock(&registry_lock);
    application.status = DEATH;
    referenced = true;
    xnet_thread_release(&application);
    assert(!orphan->abandoned);
    referenced = false;
    xnet_thread_release(&application);
    pump();
    pump();
    assert(backend_open == backend_closed && dns_live == 0 && jobs == nullptr);
    for (const Object &object : objects)
        assert(object.kind == Empty);
    assert(!spin_depth);
}
