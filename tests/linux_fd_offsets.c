// SPDX-License-Identifier: Apache-2.0
// First-party Linux ABI probe: raw syscalls, no libc or third-party runtime.
#include <stddef.h>
#include <stdint.h>

enum { RDWR = 2, CREATE = 64, TRUNCATE = 512, NONBLOCK = 2048, CLOEXEC = 02000000 };
static int report_fd = 1;
static char path[1024];

void *memset(void *out, int value, size_t size)
{
    volatile unsigned char *bytes = out;
    for (size_t index = 0; index < size; ++index) bytes[index] = (unsigned char)value;
    return out;
}

void *memcpy(void *out, const void *input, size_t size)
{
    unsigned char *bytes = out;
    const unsigned char *source = input;
    for (size_t index = 0; index < size; ++index) bytes[index] = source[index];
    return out;
}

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

static size_t length(const char *text)
{
    size_t result = 0;
    while (text[result]) ++result;
    return result;
}

static int equal(const void *left, const void *right, size_t size)
{
    const unsigned char *a = left, *b = right;
    for (size_t index = 0; index < size; ++index) if (a[index] != b[index]) return 0;
    return 1;
}

static void print(int fd, const char *text)
{
    call(1, fd, (long)text, length(text), 0, 0, 0);
}

static void failure(unsigned line)
{
    char digits[16]; unsigned count = 0;
    do { digits[count++] = (char)('0' + line % 10); line /= 10; } while (line);
    print(report_fd, "FD_FAIL line=");
    while (count) call(1, report_fd, (long)&digits[--count], 1, 0, 0, 0);
    print(report_fd, "\n");
    call(60, 1, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

#define REQUIRE(condition) do { if (!(condition)) failure(__LINE__); } while (0)

static long seek(int fd, long offset, int origin) { return call(8, fd, offset, origin, 0, 0, 0); }
static long flags(int fd, int command, long value) { return call(72, fd, command, value, 0, 0, 0); }
static void close_fd(int fd) { REQUIRE(call(3, fd, 0, 0, 0, 0, 0) == 0); }
static void write_bytes(int fd, const void *data, size_t size)
{
    REQUIRE(call(1, fd, (long)data, size, 0, 0, 0) == (long)size);
}

static void wait_child(long child)
{
    int status = -1;
    REQUIRE(call(61, child, (long)&status, 0, 0, 0, 0) == child && status == 0);
}

static int open_file(const char *root, const char *name, int mode)
{
    size_t prefix = length(root), suffix = length(name);
    REQUIRE(prefix + suffix + 2 <= sizeof(path));
    memcpy(path, root, prefix); path[prefix++] = '/';
    memcpy(path + prefix, name, suffix + 1);
    long fd = call(2, (long)path, mode, 0644, 0, 0, 0);
    REQUIRE(fd >= 0);
    return (int)fd;
}

static void duplicated_positions(const char *root)
{
    int fd = open_file(root, "dup.dat", RDWR | CREATE | TRUNCATE);
    write_bytes(fd, "A", 1);
    long alias = call(32, fd, 0, 0, 0, 0, 0);
    REQUIRE(alias >= 0);
    write_bytes(alias, "B", 1);
    REQUIRE(seek(fd, 0, 1) == 2);
    REQUIRE(flags(fd, 0, 30) == 30 && flags(fd, 1030, 31) == 31);
    write_bytes(30, "C", 1);
    REQUIRE(call(33, fd, 41, 0, 0, 0, 0) == 41);
    REQUIRE(call(292, fd, 42, CLOEXEC, 0, 0, 0) == 42);
    write_bytes(41, "D", 1); write_bytes(42, "E", 1);
    REQUIRE(seek(alias, 0, 1) == 5 && seek(31, 1, 0) == 1);
    write_bytes(30, "Z", 1);
    REQUIRE(seek(fd, 0, 1) == 2 && seek(42, 0, 1) == 2);
    REQUIRE(flags(alias, 4, NONBLOCK) == 0);
    REQUIRE((flags(fd, 3, 0) & NONBLOCK) && !(flags(42, 3, 0) & CLOEXEC));
    REQUIRE(flags(42, 1, 0) == 1 && flags(fd, 1, 0) == 0);
    REQUIRE(flags(30, 2, 1) == 0 && flags(fd, 1, 0) == 0);
    print(report_fd, "FD_CASE_PASS dup\n");

    int independent = open_file(root, "dup.dat", RDWR);
    REQUIRE(seek(independent, 0, 1) == 0 && !(flags(independent, 3, 0) & NONBLOCK));
    char data[8];
    REQUIRE(call(0, independent, (long)data, 1, 0, 0, 0) == 1 && data[0] == 'A');
    REQUIRE(seek(fd, 0, 1) == 2);
    close_fd(independent);
    print(report_fd, "FD_CASE_PASS independent_open\n");

    REQUIRE(call(18, alias, (long)"Q", 1, 4, 0, 0) == 1 && seek(fd, 0, 1) == 2);
    REQUIRE(call(17, 30, (long)data, 5, 0, 0, 0) == 5 && equal(data, "AZCDQ", 5));
    REQUIRE(seek(31, 0, 1) == 2);
    REQUIRE(call(0, fd, (long)data, 2, 0, 0, 0) == 2 && equal(data, "CD", 2));
    close_fd(fd);
    write_bytes(alias, "!", 1);
    REQUIRE(seek(42, 0, 1) == 5);
    close_fd(alias); close_fd(30); close_fd(31); close_fd(41); close_fd(42);
    print(report_fd, "FD_CASE_PASS positioned_io\n");
}

static int exec_child(void)
{
    REQUIRE(flags(63, 1, 0) == -9);
    write_bytes(1, "child-stdout\n", 13);
    write_bytes(2, "child-stderr\n", 13);
    close_fd(1);
    write_bytes(2, "child-after-close\n", 18);
    return 0;
}

static void fork_exec_redirect(const char *root, char *self)
{
    int fd = open_file(root, "fork.log", RDWR | CREATE | TRUNCATE);
    long saved_error = call(32, 2, 0, 0, 0, 0, 0);
    REQUIRE(saved_error >= 0);
    REQUIRE(call(33, fd, 1, 0, 0, 0, 0) == 1 && call(33, fd, 2, 0, 0, 0, 0) == 2);
    REQUIRE(call(292, fd, 63, CLOEXEC, 0, 0, 0) == 63);
    write_bytes(1, "parent-before\n", 14);
    long child = call(57, 0, 0, 0, 0, 0, 0);
    REQUIRE(child >= 0);
    if (!child)
    {
        char *arguments[] = {self, "--child", NULL};
        char *environment[] = {NULL};
        call(59, (long)self, (long)arguments, (long)environment, 0, 0, 0);
        failure(__LINE__);
    }
    wait_child(child);
    write_bytes(2, "parent-after\n", 13);
    REQUIRE(call(33, report_fd, 1, 0, 0, 0, 0) == 1);
    REQUIRE(call(33, saved_error, 2, 0, 0, 0, 0) == 2);
    close_fd(saved_error);
    REQUIRE(flags(63, 1, 0) == 1);
    close_fd(63);
    const char expected[] = "parent-before\nchild-stdout\nchild-stderr\nchild-after-close\nparent-after\n";
    char data[128];
    REQUIRE(seek(fd, 0, 1) == (long)sizeof(expected) - 1);
    REQUIRE(call(17, fd, (long)data, sizeof(expected) - 1, 0, 0, 0) == (long)sizeof(expected) - 1);
    REQUIRE(equal(data, expected, sizeof(expected) - 1));
    close_fd(fd);
    print(report_fd, "FD_CASE_PASS fork_exec_redirect\n");
}

static void records(int fd, unsigned role)
{
    char record[32];
    for (unsigned index = 0; index < 100; ++index)
    {
        record[0] = (char)('0' + role); record[1] = ':';
        record[2] = (char)('0' + index / 10); record[3] = (char)('0' + index % 10);
        for (unsigned byte = 4; byte < 31; ++byte) record[byte] = (char)('A' + role);
        record[31] = '\n';
        write_bytes(fd, record, sizeof(record));
    }
}

static void concurrent_writes(const char *root)
{
    int fd = open_file(root, "concurrent.log", RDWR | CREATE | TRUNCATE);
    long children[2];
    for (unsigned role = 1; role <= 2; ++role)
    {
        children[role - 1] = call(57, 0, 0, 0, 0, 0, 0);
        REQUIRE(children[role - 1] >= 0);
        if (!children[role - 1])
        {
            records(fd, role);
            call(60, 0, 0, 0, 0, 0, 0);
            __builtin_unreachable();
        }
    }
    records(fd, 0);
    wait_child(children[0]); wait_child(children[1]);
    REQUIRE(seek(fd, 0, 1) == 9600);
    char data[9600]; unsigned char seen[3][100] = {{0}};
    REQUIRE(call(17, fd, (long)data, sizeof(data), 0, 0, 0) == sizeof(data));
    for (unsigned offset = 0; offset < sizeof(data); offset += 32)
    {
        unsigned role = (unsigned)(data[offset] - '0');
        unsigned index = (unsigned)(data[offset + 2] - '0') * 10 + (unsigned)(data[offset + 3] - '0');
        REQUIRE(role < 3 && index < 100 && data[offset + 1] == ':' && data[offset + 31] == '\n');
        REQUIRE(!seen[role][index]++);
        for (unsigned byte = 4; byte < 31; ++byte) REQUIRE(data[offset + byte] == (char)('A' + role));
    }
    close_fd(fd);
    print(report_fd, "FD_CASE_PASS concurrent_writes\n");
}

static void shared_reads(const char *root)
{
    int fd = open_file(root, "read.dat", RDWR | CREATE | TRUNCATE);
    write_bytes(fd, "0123456789", 10);
    REQUIRE(seek(fd, 0, 0) == 0);
    long alias = call(32, fd, 0, 0, 0, 0, 0);
    REQUIRE(alias >= 0);
    long child = call(57, 0, 0, 0, 0, 0, 0);
    REQUIRE(child >= 0);
    char data[2];
    if (!child)
    {
        REQUIRE(call(0, alias, (long)data, 2, 0, 0, 0) == 2 && equal(data, "01", 2));
        call(60, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    wait_child(child);
    REQUIRE(call(0, fd, (long)data, 2, 0, 0, 0) == 2 && equal(data, "23", 2));
    REQUIRE(seek(alias, 6, 0) == 6);
    REQUIRE(call(0, fd, (long)data, 2, 0, 0, 0) == 2 && equal(data, "67", 2));
    close_fd(fd); close_fd(alias);
    print(report_fd, "FD_CASE_PASS shared_reads\n");
}

int fd_main(uint64_t *stack)
{
    char **arguments = (char **)(stack + 1);
    if (stack[0] == 2 && equal(arguments[1], "--child", 8)) return exec_child();
    REQUIRE(stack[0] == 2);
    report_fd = (int)call(32, 1, 0, 0, 0, 0, 0);
    REQUIRE(report_fd >= 0);
    duplicated_positions(arguments[1]);
    fork_exec_redirect(arguments[1], arguments[0]);
    concurrent_writes(arguments[1]);
    shared_reads(arguments[1]);
    print(report_fd, "FD_OFFSETS_PASS cases=6\n");
    close_fd(report_fd);
    return 0;
}

__asm__(".global _start\n_start:\nmov %rsp,%rdi\nand $-16,%rsp\ncall fd_main\nmov %eax,%edi\nmov $60,%eax\nsyscall\nud2\n");
