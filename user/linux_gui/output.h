// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "runtime.h"
#include <fcntl.h>

namespace linuxgui
{
// Desktop-launched programs have no parent terminal. Keep their diagnostics
// in a private user directory instead of dropping native stdio writes. The
// display socket stays in /tmp, but application errors survive guest shutdown.
inline bool redirect_output(const Runtime &runtime, const char *home)
{
    if (!home || home[0] != '/') return false;
    char directory[1024], path[1088];
    int size = snprintf(directory, sizeof(directory), "%s/.xj380-linux-gui", home);
    if (size < 0 || size_t(size) >= sizeof(directory)) return false;
    long made = call(83, uint64_t(directory), 0700);
    if (made < 0 && made != -17) return false;
    struct stat information = {};
    if (call(6, uint64_t(directory), uint64_t(&information)) < 0 ||
        uint32_t(information.st_uid) != runtime.uid || (information.st_mode & 0170000) != 0040000 ||
        (information.st_mode & 077) != 0) return false;
    size = snprintf(path, sizeof(path), "%s/application-%llu.log", directory,
                        static_cast<unsigned long long>(call(39)));
    if (size < 0 || size_t(size) >= sizeof(path)) return false;
    long fd = call(2, uint64_t(path), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool out = call(33, fd, 1) == 1;
    bool err = call(33, fd, 2) == 2;
    if (fd > 2) call(3, fd);
    return out && err;
}
} // namespace linuxgui
