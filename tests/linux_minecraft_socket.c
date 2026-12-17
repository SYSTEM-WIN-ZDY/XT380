// SPDX-License-Identifier: Apache-2.0
// Exercise the TCP buffer queries used by Netty through the real Linux ABI.
#include <stddef.h>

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
    size_t count = 0;
    while (text[count]) ++count;
    call(1, 1, (long)text, count, 0, 0, 0);
    return status;
}

int socket_main(void)
{
    long fd = call(41, 2, 1, 6, 0, 0, 0);
    if (fd < 0) return report("MINECRAFT_SOCKET_FAIL socket\n", 1);
    int send = -1, receive = -1, type = -1;
    unsigned length = sizeof(int);
    if (call(55, fd, 1, 7, (long)&send, (long)&length, 0) != 0 || send <= 0 || length != sizeof(int))
        return report("MINECRAFT_SOCKET_FAIL SO_SNDBUF\n", 1);
    if (call(55, fd, 1, 8, (long)&receive, (long)&length, 0) != 0 || receive <= 0 || length != sizeof(int))
        return report("MINECRAFT_SOCKET_FAIL SO_RCVBUF\n", 1);
    if (call(55, fd, 1, 3, (long)&type, (long)&length, 0) != 0 || type != 1)
        return report("MINECRAFT_SOCKET_FAIL SO_TYPE\n", 1);
    if (call(55, fd, 1, 9999, (long)&send, (long)&length, 0) != -92)
        return report("MINECRAFT_SOCKET_FAIL unknown option\n", 1);
    // Netty's TCP_NODELAY request must reach the actual TCP PCB. A successful
    // no-op setter previously left game updates waiting in Nagle's queue.
    int requested[] = {1, -1, 0};
    for (unsigned i = 0; i < sizeof(requested) / sizeof(requested[0]); ++i)
    {
        int actual = -1;
        length = sizeof(actual);
        if (call(54, fd, 6, 1, (long)&requested[i], sizeof(int), 0) != 0 ||
            call(55, fd, 6, 1, (long)&actual, (long)&length, 0) != 0 ||
            (actual != 0) != (requested[i] != 0) || length != sizeof(int))
            return report("MINECRAFT_SOCKET_FAIL TCP_NODELAY state\n", 1);
    }
    if (call(54, fd, 6, 1, (long)&type, 1, 0) != -22)
        return report("MINECRAFT_SOCKET_FAIL TCP_NODELAY short value\n", 1);
    long udp = call(41, 2, 2, 17, 0, 0, 0);
    if (udp < 0 || call(54, udp, 6, 1, (long)&type, sizeof(int), 0) != -92 ||
        call(3, udp, 0, 0, 0, 0, 0) != 0)
        return report("MINECRAFT_SOCKET_FAIL TCP_NODELAY on UDP\n", 1);
    if (call(3, fd, 0, 0, 0, 0, 0) != 0)
        return report("MINECRAFT_SOCKET_FAIL close\n", 1);
    return report("MINECRAFT_SOCKET_PASS TCP capacities, NODELAY toggle and errors\n", 0);
}

__asm__(".global _start\n_start:\nand $-16,%rsp\ncall socket_main\nmov %eax,%edi\nmov $60,%eax\nsyscall\nud2\n");
