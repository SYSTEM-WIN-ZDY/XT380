// SPDX-License-Identifier: Apache-2.0
// Linux x86-64 probes. Use the same freestanding ELF on Linux and XJ380.
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <sys/un.h>
#include <sys/wait.h>

static long call(long number, long a, long b, long c, long d, long e, long f)
{
    register long fourth __asm__("r10") = d;
    register long fifth __asm__("r8")   = e;
    register long sixth __asm__("r9")   = f;
    long          result;
    __asm__ volatile("syscall"
                     : "=a"(result)
                     : "a"(number), "D"(a), "S"(b), "d"(c), "r"(fourth), "r"(fifth), "r"(sixth)
                     : "rcx", "r11", "cc", "memory");
    return result;
}

#define sys0(n)             call(SYS_##n, 0, 0, 0, 0, 0, 0)
#define sys1(n, a)          call(SYS_##n, (long)(a), 0, 0, 0, 0, 0)
#define sys2(n, a, b)       call(SYS_##n, (long)(a), (long)(b), 0, 0, 0, 0)
#define sys3(n, a, b, c)    call(SYS_##n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define sys4(n, a, b, c, d) call(SYS_##n, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)

static void print(const char *text)
{
    size_t length = 0;
    while (text[length])
        ++length;
    sys3(write, 1, text, length);
}

static _Noreturn void finish(int code)
{
    sys1(exit_group, code);
    __builtin_unreachable();
}

#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(condition))                                                                                              \
        {                                                                                                              \
            print("WINE_ABI_CHECK " #condition "\n");                                                                  \
            finish(1);                                                                                                 \
        }                                                                                                              \
    } while (0)

// A child isolates bad mappings, signal frames and GS state from the next case.
static int wait_success(long pid)
{
    if (pid <= 0) return 0;
    const struct timespec delay = {.tv_nsec = 10000000};
    for (int attempt = 0; attempt < 1500; ++attempt)
    {
        int  status = -1;
        long result = sys4(wait4, pid, &status, WNOHANG, 0);
        if (result == pid) return status == 0;
        if (result < 0 && result != -EINTR) return 0;
        sys2(nanosleep, &delay, 0);
    }
    print("WINE_ABI_CHECK child timeout\n");
    sys2(kill, pid, SIGKILL);
    sys4(wait4, pid, 0, 0, 0);
    return 0;
}

// Keep the producer alive until each reply is consumed. Closing a descriptor
// would broadcast a general notification and could hide a lost pipe wake.
static void pipe_poll(void)
{
    int request[2], reply[2];
    CHECK(sys2(pipe2, request, 0) == 0 && sys2(pipe2, reply, 0) == 0);
    long child = sys0(fork);
    CHECK(child >= 0);
    if (!child)
    {
        CHECK(sys1(close, request[1]) == 0 && sys1(close, reply[0]) == 0);
        const struct timespec delay = {.tv_nsec = 10000000};
        for (unsigned i = 0; i < 5; ++i)
        {
            unsigned char byte;
            CHECK(sys3(read, request[0], &byte, 1) == 1 && byte == i);
            if (i == 4) finish(0);
            CHECK(sys2(nanosleep, &delay, 0) == 0);
            CHECK(sys3(write, reply[1], &byte, 1) == 1);
        }
    }
    CHECK(sys1(close, request[0]) == 0 && sys1(close, reply[1]) == 0);
    long inner = sys1(epoll_create1, 0);
    long outer = sys1(epoll_create1, 0);
    CHECK(inner >= 0 && outer >= 0);
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 1};
    CHECK(sys4(epoll_ctl, inner, EPOLL_CTL_ADD, reply[0], &event) == 0);
    event.data.u64 = 2;
    CHECK(sys4(epoll_ctl, outer, EPOLL_CTL_ADD, inner, &event) == 0);
    // The case watchdog bounds indefinite waits without a timeout rescan.
    for (unsigned char i = 0; i < 4; ++i)
    {
        CHECK(sys3(write, request[1], &i, 1) == 1);
        if (i == 0 || i == 3)
        {
            struct pollfd fd = {.fd = i == 0 ? reply[0] : (int)inner, .events = POLLIN};
            CHECK(sys3(poll, &fd, 1, -1) == 1 && fd.revents == POLLIN);
        }
        else
        {
            CHECK(sys4(epoll_wait, i == 1 ? inner : outer, &event, 1, -1) == 1);
            CHECK(event.events == EPOLLIN && event.data.u64 == i);
        }
        unsigned char byte;
        CHECK(sys3(read, reply[0], &byte, 1) == 1 && byte == i);
    }
    unsigned char done = 4;
    CHECK(sys3(write, request[1], &done, 1) == 1 && wait_success(child));
}

static void pathname(void)
{
    const struct sockaddr_un relative = {.sun_family = AF_UNIX, .sun_path = "socket"};
    const struct sockaddr_un other    = {.sun_family = AF_UNIX, .sun_path = "../socket"};
    long                     listener = sys3(socket, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(listener >= 0);
    CHECK(sys3(bind, listener, &relative, sizeof(relative)) == 0);
    CHECK(sys2(listen, listener, 1) == 0);
    struct stat info;
    CHECK(sys2(lstat, "socket", &info) == 0);
    CHECK(S_ISSOCK(info.st_mode) && info.st_uid == sys0(getuid));
    CHECK(sys2(mkdir, "other", 0700) == 0);
    CHECK(sys1(chdir, "other") == 0);
    long second = sys3(socket, AF_UNIX, SOCK_STREAM, 0);
    CHECK(second >= 0 && sys3(bind, second, &relative, sizeof(relative)) == 0);
    long client = sys3(socket, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(client >= 0 && sys3(connect, client, &other, sizeof(other)) == 0);
    long peer = sys4(accept4, listener, 0, 0, SOCK_NONBLOCK);
    CHECK(peer >= 0);
    CHECK(sys1(unlink, "../socket") == 0);
    CHECK(sys2(lstat, "../socket", &info) == -ENOENT);
    long replacement = sys3(socket, AF_UNIX, SOCK_STREAM, 0);
    CHECK(replacement >= 0 && sys3(bind, replacement, &other, sizeof(other)) == 0);
    CHECK(sys1(close, listener) == 0);
    CHECK(sys2(lstat, "../socket", &info) == 0 && S_ISSOCK(info.st_mode));
    char byte = 0;
    CHECK(sys3(write, client, "W", 1) == 1 && sys3(read, peer, &byte, 1) == 1 && byte == 'W');
}

static void rights(void)
{
    int pair[2];
    CHECK(sys4(socketpair, AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    union
    {
        struct cmsghdr header;
        unsigned char  data[CMSG_SPACE(sizeof(int))];
    } control             = {0};
    char          byte    = 0;
    struct iovec  io      = {&byte, 1};
    struct msghdr message = {
        .msg_iov = &io, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control)};
    long child = sys0(fork);
    if (child == 0)
    {
        // The parent never inherited the pipe. After exit only the queued right owns its reader.
        int pipe[2];
        CHECK(sys2(pipe2, pipe, O_NONBLOCK) == 0);
        CHECK(sys3(write, pipe[1], "P", 1) == 1);
        control.header.cmsg_len   = CMSG_LEN(sizeof(int));
        control.header.cmsg_level = SOL_SOCKET;
        control.header.cmsg_type  = SCM_RIGHTS;
        __builtin_memcpy(CMSG_DATA(&control.header), &pipe[0], sizeof(int));
        byte = 'W';
        CHECK(sys3(sendmsg, pair[0], &message, MSG_DONTWAIT) == 1);
        finish(0);
    }
    CHECK(wait_success(child));
    CHECK(sys1(close, pair[0]) == 0);
    CHECK(sys3(recvmsg, pair[1], &message, MSG_CMSG_CLOEXEC | MSG_DONTWAIT) == 1 && byte == 'W');
    CHECK(!(message.msg_flags & MSG_CTRUNC) && message.msg_controllen >= CMSG_LEN(sizeof(int)));
    CHECK(control.header.cmsg_level == SOL_SOCKET && control.header.cmsg_type == SCM_RIGHTS &&
          control.header.cmsg_len == CMSG_LEN(sizeof(int)));
    int descriptor;
    __builtin_memcpy(&descriptor, CMSG_DATA(&control.header), sizeof(int));
    CHECK(sys3(fcntl, descriptor, F_GETFD, 0) == FD_CLOEXEC);
    CHECK(sys3(read, descriptor, &byte, 1) == 1 && byte == 'P');
    CHECK(sys3(read, descriptor, &byte, 1) == 0);
}

static void locks(void)
{
    long         fd   = sys3(open, "lock", O_CREAT | O_EXCL | O_RDWR, 0600);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    CHECK(fd >= 0 && sys3(fcntl, fd, F_SETLK, &lock) == 0);
    long owner = sys0(getpid);
    long child = sys0(fork);
    if (child == 0)
    {
        struct flock query = lock;
        CHECK(sys3(fcntl, fd, F_GETLK, &query) == 0 && query.l_type == F_WRLCK && query.l_pid == owner);
        long result = sys3(fcntl, fd, F_SETLK, &lock);
        CHECK(result == -EACCES || result == -EAGAIN);
        finish(0);
    }
    CHECK(wait_success(child));
    lock.l_type = F_UNLCK;
    CHECK(sys3(fcntl, fd, F_SETLK, &lock) == 0);
}

static void noreplace(void)
{
    long flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE;
    long base  = 0x140000000L;
    CHECK(call(SYS_mmap, base, 65536, PROT_NONE, flags | MAP_NORESERVE, -1, 0) == base);
    CHECK(sys3(mprotect, base, 4096, PROT_READ | PROT_WRITE) == 0);
    *(volatile int *)base = 42;
    CHECK(call(SYS_mmap, base, 4096, PROT_NONE, flags, -1, 0) == -EEXIST);
    CHECK(*(volatile int *)base == 42);
    CHECK(sys2(munmap, base, 65536) == 0);

    // Cross a leaf table boundary and multiple shootdown batches. Preserve
    // already touched pages through PROT_NONE, then replace the entire range.
    base += 0x1f0000;
    const long length = 151 * 4096;
    CHECK(call(SYS_mmap, base, length, PROT_READ | PROT_WRITE, flags, -1, 0) == base);
    for (long offset = 0; offset < length; offset += 4096)
        *(volatile long *)(base + offset) = offset + 1;
    CHECK(sys3(mprotect, base, length, PROT_NONE) == 0);
    CHECK(sys3(mprotect, base, length, PROT_READ) == 0);
    for (long offset = 0; offset < length; offset += 4096)
        CHECK(*(volatile long *)(base + offset) == offset + 1);
    CHECK(call(SYS_mmap, base, length, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == base);
    for (long offset = 0; offset < length; offset += 4096)
        CHECK(*(volatile long *)(base + offset) == 0);
    CHECK(sys2(munmap, base, length) == 0);
}

static void kuser(void)
{
    // Wine reserves the shared data page before installing its read-only alias.
    long fd = sys2(memfd_create, "wine-abi", 0);
    CHECK(fd >= 0 && sys2(ftruncate, fd, 4096) == 0);
    long alias = call(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(alias > 0);
    long base  = 0x7ffe0000;
    long flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE;
    CHECK(call(SYS_mmap, base, 4096, PROT_NONE, flags, -1, 0) == base);
    CHECK(call(SYS_mmap, base, 4096, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0) == base);
    CHECK(sys1(close, fd) == 0);
    *(volatile int *)alias = 42;
    CHECK(*(volatile int *)base == 42);
}

static long main_cookie = 1234, thread_cookie = 5678;
static int  thread_ready;

static int gs_matches(long *expected)
{
    long *base;
    if (sys2(arch_prctl, ARCH_GET_GS, &base) != 0 || base != expected) return 0;
    long cookie;
    __asm__ volatile("movq %%gs:0,%0" : "=r"(cookie) : : "memory");
    return cookie == *expected;
}

__attribute__((used)) static _Noreturn void gs_thread(void)
{
    CHECK(gs_matches(&main_cookie));
    CHECK(sys2(arch_prctl, ARCH_SET_GS, &thread_cookie) == 0);
    for (int i = 0; i < 16; ++i)
    {
        sys0(sched_yield);
        CHECK(gs_matches(&thread_cookie));
    }
    __atomic_store_n(&thread_ready, 1, __ATOMIC_RELEASE);
    sys1(exit, 0);
    __builtin_unreachable();
}

static void gs(void)
{
    static unsigned char stack[65536] __attribute__((aligned(16)));
    CHECK(sys2(arch_prctl, ARCH_SET_GS, &main_cookie) == 0);
    long tid;
    // The child returns on an empty stack, so branch before accessing any caller locals.
    long flags = CLONE_THREAD | CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND;
    __asm__ volatile("syscall\n\ttest %%rax, %%rax\n\tjnz 1f\n\tcall gs_thread\n\tud2\n1:"
                     : "=a"(tid)
                     : "a"(SYS_clone), "D"(flags), "S"(stack + sizeof(stack))
                     : "rcx", "r11", "cc", "memory");
    CHECK(tid > 0);
    do
    {
        sys0(sched_yield);
        CHECK(gs_matches(&main_cookie));
    } while (!__atomic_load_n(&thread_ready, __ATOMIC_ACQUIRE));
}

static unsigned char         alt_stack[65536];
static volatile sig_atomic_t recovered;
extern char                  fault_site[], after_fault[];
extern void                  restore_frame(void);
__asm__(".text\nrestore_frame:\nmov $15,%eax\nsyscall\nud2\n");

static void recover(int signo, siginfo_t *info, void *context)
{
    ucontext_t *frame = context;
    uintptr_t   sp    = (uintptr_t)&frame;
    CHECK(sp >= (uintptr_t)alt_stack && sp < (uintptr_t)(alt_stack + sizeof(alt_stack)));
    CHECK(signo == SIGSEGV && info->si_addr == NULL && frame->uc_mcontext.gregs[REG_RIP] == (long)fault_site);
    frame->uc_mcontext.gregs[REG_RIP] = (long)after_fault;
    recovered                         = 1;
}

static void signals(void)
{
    stack_t stack = {.ss_sp = alt_stack, .ss_size = sizeof(alt_stack)};
    CHECK(sys2(sigaltstack, &stack, NULL) == 0);
    // rt_sigaction takes the kernel layout, which differs from glibc's struct sigaction.
    const struct
    {
        void (*handler)(int, siginfo_t *, void *);
        unsigned long flags;
        void (*restorer)(void);
        unsigned long mask;
    } action = {recover, SA_SIGINFO | SA_ONSTACK | 0x04000000UL /* SA_RESTORER */, restore_frame, 0};
    CHECK(sys4(rt_sigaction, SIGSEGV, &action, NULL, sizeof(action.mask)) == 0);
    __asm__ volatile("xor %%eax,%%eax\nfault_site:\nmovq (%%rax),%%rax\nafter_fault:" : : : "rax", "cc", "memory");
    CHECK(recovered);
}

int wine_abi_main(void)
{
    static const struct
    {
        const char *name;
        void (*run)(void);
    } cases[] = {
        {"pathname",  pathname },
        {"rights",    rights   },
        {"pipe_poll", pipe_poll},
        {"locks",     locks    },
        {"noreplace", noreplace},
        {"kuser",     kuser    },
        {"gs",        gs       },
        {"signals",   signals  }
    };
    char          directory[48] = "/tmp/wine-abi-";
    unsigned long pid           = sys0(getpid);
    size_t        end           = sizeof("/tmp/wine-abi-") - 1;
    do
    {
        directory[end++]  = '0' + pid % 10;
        pid              /= 10;
    } while (pid);
    int      created  = sys2(mkdir, directory, 0700) == 0;
    unsigned failures = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        long child = sys0(fork);
        if (!child)
        {
            if (cases[i].run == pathname || cases[i].run == locks) CHECK(created && sys1(chdir, directory) == 0);
            cases[i].run();
            finish(0);
        }
        int ok = wait_success(child);
        print(ok ? "WINE_ABI_PASS " : "WINE_ABI_FAIL ");
        print(cases[i].name);
        print("\n");
        failures += !ok;
    }
    if (created && sys1(chdir, directory) == 0)
    {
        sys1(unlink, "socket");
        sys1(unlink, "other/socket");
        sys1(rmdir, "other");
        sys1(unlink, "lock");
        sys1(chdir, "/");
        sys1(rmdir, directory);
    }
    print("WINE_ABI_DONE failed=");
    char count[] = {(char)('0' + failures), '\n', 0};
    print(count);
    return failures != 0;
}

__asm__(
    ".text\n.global _start\n_start:\nand $-16,%rsp\ncall wine_abi_main\nmov %eax,%edi\nmov $60,%eax\nsyscall\nud2\n");
