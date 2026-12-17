// SPDX-License-Identifier: Apache-2.0
// A real mapping or a full-width negative errno are valid; a truncated errno is not.
#include <stddef.h>
#include <stdint.h>

static long call(long number, long a, long b, long c, long d, long e, long f)
{
    register long fourth __asm__("r10") = d;
    register long fifth __asm__("r8") = e;
    register long sixth __asm__("r9") = f;
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(number), "D"(a), "S"(b), "d"(c),
                     "r"(fourth), "r"(fifth), "r"(sixth) : "rcx", "r11", "cc", "memory");
    return result;
}

static int report(const char *text, int status)
{
    size_t length = 0;
    while (text[length]) ++length;
    call(1, 1, (long)text, length, 0, 0, 0);
    return status;
}

int mmap_main(void)
{
    static const char path[] = "/tmp/xj380-minecraft-mapping.bin";
    static unsigned char data[4096];
    for (size_t index = 0; index < sizeof(data); ++index) data[index] = (unsigned char)(index ^ 0x5a);
    long fd = call(2, (long)path, 2 | 64 | 512, 0600, 0, 0, 0);
    if (fd < 0) return report("TMPFS_MMAP_FAIL open\n", 1);
    if (call(1, fd, (long)data, sizeof(data), 0, 0, 0) != (long)sizeof(data))
        return report("TMPFS_MMAP_FAIL write\n", 1);
    long result = call(9, 0, sizeof(data), 1, 2, fd, 0);
    call(3, fd, 0, 0, 0, 0, 0);
    call(87, (long)path, 0, 0, 0, 0, 0);
    if (result < 0 && result >= -4095) return report("TMPFS_MMAP_PASS errno\n", 0);
    if (result <= 0 || ((uintptr_t)result & 4095))
        return report("TMPFS_MMAP_FAIL invalid address\n", 1);
    const unsigned char *mapped = (const unsigned char *)result;
    for (size_t index = 0; index < sizeof(data); ++index)
        if (mapped[index] != data[index]) return report("TMPFS_MMAP_FAIL contents\n", 1);
    if (call(11, result, sizeof(data), 0, 0, 0, 0) != 0)
        return report("TMPFS_MMAP_FAIL unmap\n", 1);
    return report("TMPFS_MMAP_PASS private mapping\n", 0);
}

__asm__(".global _start\n_start:\nand $-16,%rsp\ncall mmap_main\nmov %eax,%edi\nmov $60,%eax\nsyscall\nud2\n");
