// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

namespace linuxgui
{
inline long call(uint64_t number, uint64_t first = 0, uint64_t second = 0, uint64_t third = 0,
                 uint64_t fourth = 0, uint64_t fifth = 0)
{
    register uint64_t r10 asm("r10") = fourth;
    register uint64_t r8 asm("r8") = fifth;
    asm volatile("syscall" : "+a"(number) : "D"(first), "S"(second), "d"(third), "r"(r10), "r"(r8) :
                 "rcx", "r11", "cc", "memory");
    return long(number);
}

// Construct this only after permission prompts: the existing native grant
// policy can change Visitor into Custom, which also changes its Linux UID.
struct Runtime
{
    uint32_t uid;
    char directory[96], socket_path[108];

    explicit Runtime(uint32_t owner, const char *base = "/tmp") : uid(owner)
    {
        int count = snprintf(directory, sizeof(directory), "%s/xj380-runtime-%u", base, uid);
        if (count < 0 || size_t(count) >= sizeof(directory)) directory[0] = 0;
        count = snprintf(socket_path, sizeof(socket_path), "%s/wayland-0", directory);
        if (!directory[0] || count < 0 || size_t(count) >= sizeof(socket_path)) socket_path[0] = 0;
    }

    long prepare() const
    {
        if (!socket_path[0]) return -36;
        long made = call(83, uint64_t(directory), 0700);
        if (made < 0 && made != -17) return made;
        struct stat information = {};
        long inspected = call(6, uint64_t(directory), uint64_t(&information));
        if (inspected < 0) return inspected;
        // lstat rejects symlinks. Never repair ownership or permissions on an
        // existing path, and never unlink a different process's endpoint.
        if (uint32_t(information.st_uid) != uid || (information.st_mode & 0170000) != 0040000 ||
            (information.st_mode & 077) != 0) return -13;
        return 0;
    }

    long probe() const
    {
        if (!socket_path[0]) return -36;
        struct { uint16_t family; char path[108]; } address = {1, {0}};
        strcpy(address.path, socket_path);
        long fd = call(41, 1, 1 | 00004000 | 02000000, 0);
        if (fd < 0) return fd;
        long result = call(42, fd, uint64_t(&address), 2 + strlen(socket_path) + 1);
        if (result == -115)
        {
            struct { int fd; int16_t events, revents; } pending = {int(fd), 4, 0};
            long ready = call(7, uint64_t(&pending), 1, 100);
            int error = 0;
            uint32_t bytes = sizeof(error);
            result = ready > 0 ? call(55, fd, 1, 4, uint64_t(&error), uint64_t(&bytes)) : -11;
            if (!result && (bytes != sizeof(error) || error)) result = error ? -error : -5;
        }
        if (!result)
        {
            struct { int pid; uint32_t uid, gid; } credentials = {};
            uint32_t bytes = sizeof(credentials);
            result = call(55, fd, 1, 17, uint64_t(&credentials), uint64_t(&bytes));
            if (!result && (bytes != sizeof(credentials) || credentials.uid != uid)) result = -13;
        }
        call(3, fd);
        return result;
    }
};
} // namespace linuxgui
