// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <time.h>

static unsigned calls;
static uint64_t arguments[7];
static int64_t kernel_result;
static uint64_t enter_syscall(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                              uint64_t d, uint64_t e, uint64_t f)
{
    const uint64_t values[] = {number, a, b, c, d, e, f};
    for (unsigned i = 0; i < 7; ++i) arguments[i] = values[i];
    ++calls;
    return uint64_t(kernel_result);
}
static long __xposix_ret(uint64_t raw)
{
    if (int64_t(raw) < 0) { errno = int(-int64_t(raw)); return -1; }
    return long(raw);
}
#define utimensat runtime_utimensat
#include "utimens_runtime_production.inc"
#undef utimensat

int main()
{
    const char *path = "/file";
    timespec times[2] = {{-1, 123}, {0x80000000LL, 456}};
    kernel_result = 0;
    assert(runtime_utimensat(-100, path, times, 0x100) == 0 && calls == 1);
    assert(arguments[0] == 280 && int64_t(arguments[1]) == -100 && arguments[2] == uintptr_t(path) &&
           arguments[3] == uintptr_t(times) && arguments[4] == 0x100 && !arguments[5] && !arguments[6]);
    kernel_result = -EROFS;
    assert(runtime_utimensat(7, nullptr, nullptr, 0) == -1 && errno == EROFS && calls == 2);
    assert(arguments[1] == 7 && !arguments[2] && !arguments[3] && !arguments[4]);
    puts("utimensat runtime enters the real syscall ABI and propagates kernel errors");
}
