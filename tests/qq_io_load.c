// SPDX-License-Identifier: Apache-2.0
// Disposable runtimeprobe guest only. Start bounded ext4 writers alongside
// the unmodified packaged client, without touching any application files.
#define _POSIX_C_SOURCE 200809L
#include <cpuid.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// Linux clients use both interfaces for instruction selection. Check the
// real guest before starting the workload, without executing AVX instructions.
static uint32_t vector_mismatch(void)
{
    unsigned a, b, c, d;
    uint32_t result = 0;
    if (!__get_cpuid(1, &a, &b, &c, &d) || !(d & bit_SSE2)) return 4;
    if (c & (bit_AVX | bit_FMA | bit_F16C)) result |= 1;
    if (__get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & (bit_AVX2 | bit_AVX512F))) result |= 1;

    FILE *info = fopen("/proc/cpuinfo", "r");
    if (!info) return result | 4;
    char line[2048];
    int found = 0;
    while (fgets(line, sizeof(line), info))
    {
        if (strncmp(line, "flags", 5)) continue;
        found = strstr(line, " sse2 ") != NULL;
        if (strstr(line, " avx") || strstr(line, " fma ") || strstr(line, " f16c ")) result |= 2;
        break;
    }
    fclose(info);
    return found ? result : result | 4;
}

static void write_load(unsigned id, uint32_t mismatch)
{
    char path[96];
    snprintf(path, sizeof(path), "/users/runtimeprobe/.qq-load-%u", id);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) _exit(3);

    // Give the loader a head start, then overlap the login panels and
    // input tests. Overwriting one small record keeps disk usage bounded.
    sleep(8);
    uint32_t record[64] = {0};
    record[1] = mismatch;
    const struct timespec delay = {0, 1000000};
    for (uint32_t i = 1; i <= 30000; ++i)
    {
        record[0] = i;
        record[63] = ~i;
        if (pwrite(fd, record, sizeof(record), 0) != sizeof(record)) _exit(4);
        nanosleep(&delay, NULL);
    }
    _exit(0);
}

int main(int argc, char **argv)
{
    if (argc < 3 || argv[1][0] < '1' || argv[1][0] > '4' || argv[1][1] || strcmp(argv[2], "/opt/QQ/qq"))
        return 2;
    unsigned count = argv[1][0] - '0';
    uint32_t mismatch = vector_mismatch();
    for (unsigned i = 0; i < count; ++i)
    {
        pid_t pid = fork();
        if (pid == 0) write_load(i, mismatch);
        if (pid < 0) return 3;
    }
    execv(argv[2], argv + 2);
    return 4;
}
