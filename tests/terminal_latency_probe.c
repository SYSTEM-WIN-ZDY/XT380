#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef XAPI_OUTPUT_SERIAL
#error Build with the production XAPI_OUTPUT_SERIAL syscall number
#endif

static void report(const char *format, ...)
{
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    fputs(text, stdout);
    fflush(stdout);
    FILE *result = fopen("/users/runtimeprobe/latency.txt", "w");
    if (result)
    {
        fputs(text, result);
        fflush(result);
        fsync(fileno(result));
        fclose(result);
    }
    syscall(XAPI_OUTPUT_SERIAL, text);
}

static unsigned long long now_ms(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value)) _exit(90);
    return (unsigned long long)value.tv_sec * 1000 + value.tv_nsec / 1000000;
}

static void send_all(int fd, const char *text, size_t length)
{
    while (length)
    {
        ssize_t count = write(fd, text, length);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) _exit(91);
        text += count;
        length -= count;
    }
}

static int receive(int fd, const char *token, unsigned expected_x)
{
    char pending[8192] = {0};
    size_t used = 0;
    unsigned seen_x = 0;
    unsigned long long deadline = now_ms() + 60000;
    while (now_ms() < deadline)
    {
        struct pollfd descriptor = {.fd = fd, .events = POLLIN};
        int ready = poll(&descriptor, 1, 100);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || descriptor.revents & (POLLERR | POLLNVAL)) return -1;
        if (!ready) continue;
        char data[1024];
        ssize_t count = read(fd, data, sizeof(data));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return -1;
        for (ssize_t i = 0; i < count; ++i) seen_x += data[i] == 'x';
        if (expected_x && seen_x >= expected_x) return 0;
        if (used + (size_t)count >= sizeof(pending))
        {
            size_t keep = token ? strlen(token) : 0;
            if (keep > used) keep = used;
            memmove(pending, pending + used - keep, keep);
            used = keep;
        }
        memcpy(pending + used, data, count);
        used += count;
        pending[used] = 0;
        if (token && strstr(pending, token)) return 0;
    }
    report("TERMINAL_LATENCY FAIL timeout token=%s\n", token ? token : "echo");
    return -1;
}

int main(void)
{
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) || unlockpt(master)) return 1;
    char *name = ptsname(master);
    if (!name) return 2;
    // Keep a slave reference across fork so an initial master poll cannot
    // mistake the child's not-yet-opened terminal for a completed session.
    int slave = open(name, O_RDWR | O_NOCTTY);
    if (slave < 0) return 3;
    pid_t child = fork();
    if (!child)
    {
        setsid();
        ioctl(slave, TIOCSCTTY, 0);
        for (int fd = 0; fd < 3; ++fd) dup2(slave, fd);
        if (slave > 2) close(slave);
        close(master);
        char *environment[] = {"PATH=/usr/bin:/bin", "TERM=xterm-256color", "LC_ALL=C",
                               "PS1=termprobe> ", "HISTFILE=/dev/null", NULL};
        char *arguments[] = {"bash", "--noprofile", "--norc", "-i", NULL};
        execve("/usr/bin/bash", arguments, environment);
        _exit(127);
    }
    close(slave);
    if (child < 0) return 4;
    int result = 5;
    if (receive(master, "termprobe> ", 0)) goto done;

    // Readline echoes on stderr. A burst must not wait for a diagnostic UART.
    char input[256];
    memset(input, 'x', sizeof(input));
    unsigned long long start = now_ms();
    send_all(master, input, sizeof(input));
    if (receive(master, NULL, sizeof(input))) goto done;
    unsigned long long echo_ms = now_ms() - start;
    send_all(master, "\025\n", 2);

    const char *burst = "for ((i=0;i<256;i++)); do printf x >&2; done; printf '\\nprobe_%s\\n' done\n";
    start = now_ms();
    send_all(master, burst, strlen(burst));
    // Ctrl-U may redraw a prompt before Enter is processed. Wait for a unique
    // command result, not that stale prompt or the echoed command's text.
    if (receive(master, "\nprobe_done", 0)) goto done;
    unsigned long long stderr_ms = now_ms() - start;

    const char *launch = "for ((i=0;i<8;i++)); do /usr/bin/bash --noprofile --norc -c :; done; "
                         "printf '\\nlaunch_%s\\n' done\n";
    start = now_ms();
    send_all(master, launch, strlen(launch));
    if (receive(master, "\nlaunch_done", 0)) goto done;
    unsigned long long launch_ms = now_ms() - start;
    report("TERMINAL_LATENCY PASS echo_256_ms=%llu stderr_256_ms=%llu launch_8_ms=%llu\n",
           echo_ms, stderr_ms, launch_ms);
    result = 0;
done:
    send_all(master, "exit\n", 5);
    close(master);
    if (result) kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    return result;
}
