// SPDX-License-Identifier: Apache-2.0
#include "../user/xapi/include/xtuiapi.h"
#include "../user/xapi/include/libsys.h"
#include "../user/xapi/include/xnet_runtime.h"
#include "../user/xapi/include/string.h"

static bool require(bool ok, const char *step)
{
    if (!ok)
    {
        char message[160];
        strcpy(message, "RNG_PROBE FAIL ");
        strcat(message, step);
        strcat(message, "\n");
        xapi_OutputSerial(message);
    }
    return ok;
}

int main(int, char **, char **)
{
    uint8_t first[64];
#if RNG_EXPECT_SECURE
    uint8_t second[64];
#endif
    memset(first, 0xcc, sizeof(first));
    int secure = xapi_secure_random(first, sizeof(first));
#if RNG_EXPECT_SECURE
    if (!require(secure == 0, "secure source")) return 1;
    if (!require(xapi_secure_random(second, sizeof(second)) == 0 && memcmp(first, second, sizeof(first)),
                 "independent secure output")) return 1;
#else
    if (!require(secure == -61, "secure source unavailable")) return 1;
    for (uint8_t byte : first) if (!require(byte == 0, "failed output wipe")) return 1;
#endif
    if (!require(xapi_random_bytes(first, sizeof(first)) == 0, "ordinary compatibility output")) return 1;
    if (!require((int64_t)enter_syscall(318, (uint64_t)first, 64, 8, 0, 0, 0) == -22, "invalid flags")) return 1;
    if (!require(enter_syscall(318, 0, 0, 0, 0, 0, 0) == 0, "zero length")) return 1;
    xapi_OutputSerial((char *)"RNG_PROBE random API passed\n");
    int64_t created = (int64_t)xapi_UserCreateFirst((char *)"rngprobe", (char *)"Disposable-Rng-Probe-123");
#if RNG_EXPECT_SECURE
    if (!require(created == 0, "first account with RSA/OAEP and password salt")) return 1;
#else
    if (!require(created == -61, "account refuses weak entropy")) return 1;
#endif
    xapi_OutputSerial((char *)"RNG_PROBE PASS\n");
    return 0;
}
