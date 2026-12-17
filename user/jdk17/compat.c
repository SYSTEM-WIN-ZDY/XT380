#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

// This explicit JDK profile treats lib/modules as immutable for the lifetime
// of the VM. It does not emulate shared-map coherence or writable mappings.
static void *map_jdk_image(void *address, size_t length, int prot, int flags, int fd, off_t offset)
{
    void *result = (void *)syscall(SYS_mmap, address, length, prot, flags, fd, offset);
    if (result != MAP_FAILED || errno != EOPNOTSUPP || prot != PROT_READ || offset != 0 ||
        (flags & (MAP_SHARED | MAP_PRIVATE | MAP_ANONYMOUS)) != MAP_SHARED) return result;
    int original_error = errno;
    char descriptor[64], path[512];
    snprintf(descriptor, sizeof(descriptor), "/proc/self/fd/%d", fd);
    ssize_t size = readlink(descriptor, path, sizeof(path) - 1);
    if (size < 0) { errno = original_error; return result; }
    path[size] = 0;
    if (strcmp(path, "/usr/lib/jvm/jdk-17/lib/modules")) { errno = original_error; return result; }
    return (void *)syscall(SYS_mmap, address, length, prot, (flags & ~MAP_SHARED) | MAP_PRIVATE, fd, offset);
}

void *mmap(void *address, size_t length, int prot, int flags, int fd, off_t offset)
{
    return map_jdk_image(address, length, prot, flags, fd, offset);
}

void *mmap64(void *address, size_t length, int prot, int flags, int fd, off64_t offset)
{
    return map_jdk_image(address, length, prot, flags, fd, offset);
}
