#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <x3api.h>
#include <xnet.h>

namespace {
constexpr uint32_t      MIB      = 1024 * 1024;
constexpr uint32_t      MAX_MIB  = 256;
constexpr uint32_t      MAX_RUNS = 20;
constexpr XNetIoOptions IO       = {sizeof(IO), XNET_ABI_VERSION, 30000, 0, 0};
uint8_t                 payload[XNET_MAX_TRANSFER_BYTES];

bool parse_number(const char *text, uint32_t maximum, uint32_t &value)
{
    value = 0;
    for (; *text; ++text)
    {
        if (*text < '0' || *text > '9') return false;
        value = value * 10 + (*text - '0');
        if (value > maximum) return false;
    }
    return value != 0;
}

uint64_t monotonic_ns()
{
    timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
}

XNetResult transfer_exact(XNetHandle socket, uint8_t *buffer, uint32_t length, bool upload)
{
    while (length)
    {
        XNetResult count = upload ? xapi_NetSend(socket, buffer, length, &IO)
                                  : xapi_NetReceive(socket, buffer, length, &IO);
        if (count < 0) return count;
        if (count == 0) return -ECONNRESET;
        buffer += count;
        length -= count;
    }
    return 0;
}

XNetResult expect_byte(XNetHandle socket, uint8_t expected)
{
    uint8_t    received;
    XNetResult result = transfer_exact(socket, &received, 1, false);
    if (result < 0) return result;
    return received == expected ? 0 : -EPROTO;
}

XNetResult measure(XNetHandle socket, uint32_t bytes, uint32_t chunk_limit, bool upload, uint64_t &elapsed_ns)
{
    // XNP1 request: magic, direction, and the 32-bit payload length in network byte order.
    uint8_t    request[] = {'X', 'N', 'P', '1', uint8_t(upload ? 'U' : 'D'),
                            uint8_t(bytes >> 24), uint8_t(bytes >> 16), uint8_t(bytes >> 8), uint8_t(bytes)};
    XNetResult result = transfer_exact(socket, request, sizeof(request), true);
    if (result == 0) result = expect_byte(socket, 'R');
    if (result < 0) return result;

    const uint64_t start = monotonic_ns();
    if (start == 0) return -EIO;
    for (uint32_t remaining = bytes; remaining != 0;)
    {
        uint32_t   chunk = remaining < chunk_limit ? remaining : chunk_limit;
        XNetResult count = upload ? xapi_NetSend(socket, payload, chunk, &IO)
                                  : xapi_NetReceive(socket, payload, chunk, &IO);
        if (count < 0) return count;
        if (count == 0) return -ECONNRESET;
        remaining -= count;
    }
    // Let the host stop its download timer after the guest has read the payload.
    uint64_t end = 0;
    if (!upload)
    {
        end = monotonic_ns();
        uint8_t complete = 'K';
        result = transfer_exact(socket, &complete, 1, true);
        if (result < 0) return result;
    }
    // For upload the peer acknowledges receipt, and for download it acknowledges our confirmation.
    result = expect_byte(socket, 'K');
    if (result < 0) return result;
    if (upload) end = monotonic_ns();
    if (end <= start) return -EIO;
    elapsed_ns = end - start;
    return 0;
}

bool run_transfer(const XNetEndpoint &peer, uint32_t bytes, uint32_t chunk_limit, unsigned run, bool upload)
{
    const XNetOpenDesc desc = {sizeof(desc), XNET_ABI_VERSION, peer.address.family, XNET_TCP, 0, 0, {0, 0}};
    XNetHandle        socket     = XNET_INVALID_HANDLE;
    uint64_t          elapsed_ns = 0;
    XNetResult        result     = xapi_NetOpen(&desc, &socket);
    if (result == 0)
    {
        result = xapi_NetConnect(socket, &peer, &IO);
        if (result == 0) result = measure(socket, bytes, chunk_limit, upload, elapsed_ns);
        xapi_NetClose(socket);
    }

    char        message[160];
    const char *direction = upload ? "upload" : "download";
    if (result == 0)
    {
        const uint64_t rate = uint64_t(bytes) * 8 * 1000 * 100 / elapsed_ns;
        snprintf(message, sizeof(message), "netperf run=%u direction=%s bytes=%u elapsed_ns=%llu mbps=%llu.%02llu\n",
                 run, direction, bytes, (unsigned long long)elapsed_ns, (unsigned long long)(rate / 100),
                 (unsigned long long)(rate % 100));
    }
    else
    {
        snprintf(message, sizeof(message), "netperf run=%u direction=%s error=%lld\n", run, direction,
                 (long long)result);
    }
    fputs(message, stdout);
    xapi_OutputSerial(message);
    return result == 0;
}
} // namespace

extern "C" int main(int argc, char *argv[], char *[])
{
    const char  *address = argc > 1 ? argv[1] : "10.0.2.2";
    const bool   help    = argc == 2 && strcmp(address, "--help") == 0;
    uint32_t     port    = 5209;
    uint32_t     mib     = 16;
    uint32_t     runs    = 3;
    XNetEndpoint peer    = {};

    if (help || argc > 5 || xapi_NetParseAddress(address, &peer.address) < 0 ||
        (argc > 2 && !parse_number(argv[2], 65535, port)) ||
        (argc > 3 && !parse_number(argv[3], MAX_MIB, mib)) ||
        (argc > 4 && !parse_number(argv[4], MAX_RUNS, runs)))
    {
        printf("Usage: netperf.elf [ip-address [port [MiB [runs]]]]\n"
               "Defaults: 10.0.2.2 5209 16 3. Each run transfers MiB in both directions.\n");
        return help ? 0 : 2;
    }

    XNetCapabilities caps = {};
    caps.size = sizeof(caps);
    caps.version = XNET_ABI_VERSION;
    uint32_t chunk_limit = sizeof(payload);
    if (xapi_NetGetCapabilities(&caps) == 0 && caps.max_transfer_bytes != 0 &&
        caps.max_transfer_bytes < chunk_limit)
        chunk_limit = caps.max_transfer_bytes;

    peer.port = uint16_t(port);
    for (unsigned run = 1; run <= runs; ++run)
    {
        if (!run_transfer(peer, mib * MIB, chunk_limit, run, true)) return 1;
        if (!run_transfer(peer, mib * MIB, chunk_limit, run, false)) return 1;
    }
    return 0;
}
