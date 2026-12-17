#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#define syscall probe_syscall
#define readlink probe_readlink
#define mmap profile_mmap
#define mmap64 profile_mmap64
#include "../user/jdk17/compat.c"
#undef syscall
#undef readlink
#undef mmap
#undef mmap64

static unsigned calls, links;
static const char *target = "/usr/lib/jvm/jdk-17/lib/modules";
static int returned_flags;

long probe_syscall(long number, ...)
{
    assert(number == SYS_mmap);
    va_list args;
    va_start(args, number);
    (void)va_arg(args, void *);
    (void)va_arg(args, size_t);
    (void)va_arg(args, int);
    int flags = va_arg(args, int);
    (void)va_arg(args, int);
    (void)va_arg(args, off_t);
    va_end(args);
    ++calls;
    returned_flags = flags;
    if (flags & MAP_SHARED) { errno = EOPNOTSUPP; return -1; }
    return 0x400000;
}

ssize_t probe_readlink(const char *path, char *out, size_t size)
{
    ++links;
    assert(!strcmp(path, "/proc/self/fd/9"));
    if (!target) { errno = ENOENT; return -1; }
    size_t length = strlen(target);
    assert(length < size);
    memcpy(out, target, length);
    return length;
}

int main(void)
{
    assert(profile_mmap(NULL, 4096, PROT_READ, MAP_SHARED, 9, 0) == (void *)0x400000);
    assert(calls == 2 && links == 1 && returned_flags == MAP_PRIVATE);
    calls = links = 0;
    assert(profile_mmap64(NULL, 4096, PROT_READ, MAP_SHARED, 9, 0) == (void *)0x400000);
    assert(calls == 2 && links == 1);
    for (unsigned test = 0; test < 5; ++test)
    {
        calls = links = 0;
        int prot = test == 0 ? PROT_READ | PROT_WRITE : PROT_READ;
        int flags = test == 1 ? MAP_SHARED | MAP_ANONYMOUS : MAP_SHARED;
        off_t offset = test == 2 ? 4096 : 0;
        target = test == 3 ? "/some/other/modules" : test == 4 ? NULL : "/usr/lib/jvm/jdk-17/lib/modules";
        assert(profile_mmap(NULL, 4096, prot, flags, 9, offset) == MAP_FAILED);
        assert(calls == 1 && errno == EOPNOTSUPP);
    }
    calls = links = 0;
    assert(profile_mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, 9, 0) == (void *)0x400000);
    assert(calls == 1 && links == 0);
    puts("PASS: JDK adapter preserves unrelated/writable/offset mappings and errno");
}
