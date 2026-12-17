// SPDX-License-Identifier: Apache-2.0
// Hosted boundary for the production browser binding, sharing the OS entropy
// API rather than requiring XJ380 syscalls in Linux DOM/QuickJS regressions.
#include <cerrno>
#include <cstdint>
#include <sys/random.h>

extern "C" int xapi_random_bytes(void *out, uint32_t bytes)
{
    auto *data = static_cast<uint8_t *>(out);
    uint32_t done = 0;
    while (done < bytes)
    {
        ssize_t got = getrandom(data + done, bytes - done, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -EIO;
        done += uint32_t(got);
    }
    return 0;
}
