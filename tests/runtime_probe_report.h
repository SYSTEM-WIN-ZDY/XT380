// SPDX-License-Identifier: Apache-2.0
#pragma once

// Serial records can be dropped under network load. Keep the probe's actual
// assertions independently readable after the owned VM has stopped.
extern "C" unsigned long long enter_syscall(unsigned long long, unsigned long long, unsigned long long,
                                           unsigned long long, unsigned long long, unsigned long long,
                                           unsigned long long);

namespace probe_report
{
static char data[32768];
static unsigned used;
static bool overflow;

static void append(const char *message)
{
    while (*message)
    {
        if (used == sizeof(data)) { overflow = true; return; }
        data[used++] = *message++;
    }
}

static bool save(const char *path)
{
    if (overflow) return false;
    long long descriptor = enter_syscall(2, reinterpret_cast<unsigned long long>(path),
                                         1 | 64 | 512, 0600, 0, 0, 0);
    if (descriptor < 0) return false;
    unsigned done = 0;
    while (done < used)
    {
        long long written = enter_syscall(1, descriptor, reinterpret_cast<unsigned long long>(data + done),
                                         used - done, 0, 0, 0);
        if (written <= 0 || static_cast<unsigned long long>(written) > used - done)
        {
            enter_syscall(3, descriptor, 0, 0, 0, 0, 0);
            return false;
        }
        done += unsigned(written);
    }
    bool synced = enter_syscall(74, descriptor, 0, 0, 0, 0, 0) == 0;
    bool closed = enter_syscall(3, descriptor, 0, 0, 0, 0, 0) == 0;
    return synced && closed;
}
}
