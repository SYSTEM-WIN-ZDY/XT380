// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <cstdlib>
#include <cstring>

#define sys_(name, ...) uint64_t sys_##name(__VA_ARGS__)
#define SYSCALL_FAULT_(name) uint64_t(-int(name))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
constexpr size_t USER_IO_BOUNCE_BYTES = 16;
static bool ready, mapped = true, nonblock;
static unsigned secure_calls, fail_after, copies, copy_failure;
static void *current_user_pagedir() { return nullptr; }
static bool user_range_mapped(void *, const void *, size_t) { return mapped; }
static bool copy_to_user_pagedir(void *, void *out, const void *in, size_t bytes)
{
    if (++copies >= copy_failure && copy_failure) return false;
    memcpy(out, in, bytes);
    return true;
}

static bool get_secure_random_bytes(void *out, size_t bytes, void * = nullptr, bool nonblocking = false)
{
    nonblock = nonblocking;
    ++secure_calls;
    bool ok = ready && (!fail_after || secure_calls < fail_after);
    memset(out, ok ? 0x67 : 0, bytes);
    return ok;
}

static void get_random_bytes(void *out, size_t bytes) { memset(out, 0x21, bytes); }
#include "handler.inc"
#define UNUSED(value) (void)(value)
constexpr size_t VFS_STATUS_FAILED = size_t(-1);
static int file_error;
static void permissions_set_file_error(int error) { file_error = error; }
#include "urandom.inc"
struct ProcessExit { uint64_t status; };
#define SYS_EXIT_GROUP 231
static void xapi_OutputSerial(char *message) { assert(strstr(message, "secure random source unavailable")); }

uint64_t enter_syscall(uint64_t nr, uint64_t out, uint64_t bytes, uint64_t flags, uint64_t, uint64_t, uint64_t)
{
    if (nr == SYS_EXIT_GROUP) throw ProcessExit{out};
    assert(nr == 318);
    return sys_getrandom(reinterpret_cast<void *>(out), bytes, flags);
}

#include "sdk.inc"
#include "compat.inc"

int main()
{
    uint8_t out[65];
    assert(sys_getrandom(nullptr, 0, 0) == 0);
    assert(int64_t(sys_getrandom(nullptr, 1, 0)) == -EINVAL);
    for (unsigned flag : {6U, 7U, 8U, 0xffffffffU})
        assert(int64_t(sys_getrandom(out, sizeof(out), flag)) == -EINVAL);
    mapped = false;
    assert(int64_t(sys_getrandom(out, sizeof(out), 0)) == -EFAULT);
    mapped = true;
    assert(int64_t(sys_getrandom(out, sizeof(out), 1)) == -EAGAIN && nonblock);
    assert(int64_t(sys_getrandom(out, sizeof(out), 0)) == -ENODATA && !nonblock);
    memset(out, 0xcc, sizeof(out));
    assert(xapi_secure_random(out, sizeof(out)) == -ENODATA);
    for (auto byte : out) assert(byte == 0);
    assert(xapi_random_bytes(out, sizeof(out)) == 0);
    for (auto byte : out) assert(byte == 0x21);
    ready = true;
    assert(xapi_secure_random(out, sizeof(out)) == 0);
    for (auto byte : out) assert(byte == 0x67);
    secure_calls = 0;
    fail_after = 2;
    assert(xapi_secure_random(out, sizeof(out)) == -ENODATA);
    for (auto byte : out) assert(byte == 0);
    fail_after = 0;
    copies = 0;
    copy_failure = 2;
    assert(xapi_secure_random(out, sizeof(out)) == -EFAULT);
    for (auto byte : out) assert(byte == 0);
    assert(xapi_secure_random(nullptr, 0) == 0);
    assert(xapi_secure_random(nullptr, 1) == -EINVAL);
    copy_failure = 0;
    ready = true;
    assert(urandom_read(0, out, sizeof(out), 0) == sizeof(out));
    assert(compat_arc4random() == 0x67676767);
    assert(compat_getentropy(out, sizeof(out)) == 0);
    assert(compat_getentropy(out, 257) == -1);
    ready = false;
    assert(urandom_read(0, out, sizeof(out), 0) == VFS_STATUS_FAILED && file_error == ENODATA);
    for (auto byte : out) assert(byte == 0);
    assert(compat_getentropy(out, sizeof(out)) == -1);
    try { compat_arc4random(); assert(false); }
    catch (const ProcessExit &exit) { assert(exit.status == 127); }
    puts("getrandom flags/readiness/short reads, urandom, getentropy, arc4random and XAPI failure wipes passed");
}
