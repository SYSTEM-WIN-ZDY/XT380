// SPDX-License-Identifier: Apache-2.0
// Real Linux filesystem/socket checks for the production runtime helper.
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../user/linux_gui/runtime.h"
#include "../user/linux_gui/output.h"

int main()
{
    char temporary[] = "/tmp/xj380-linux-gui-XXXXXX";
    char *base = mkdtemp(temporary);
    assert(base);
    uint32_t uid = uint32_t(getuid());
    linuxgui::Runtime runtime(uid, base);
    assert(!runtime.prepare() && !runtime.prepare());
    struct stat information = {};
    assert(!lstat(runtime.directory, &information) && (information.st_mode & 0777) == 0700);
    long missing_peer = runtime.probe();
    if (missing_peer == -EPERM)
    {
        assert(!rmdir(runtime.directory) && !rmdir(base));
        puts("Linux GUI runtime: host policy denies raw socket syscalls; runtime checks skipped");
        return 77;
    }
    if (missing_peer != -ENOENT)
        fprintf(stderr, "runtime probe for missing peer returned %ld (expected %d)\n", missing_peer, -ENOENT);
    assert(missing_peer == -ENOENT);
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(listener >= 0);
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, runtime.socket_path);
    assert(!bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) && !listen(listener, 8));
    for (unsigned round = 0; round < 4; ++round)
    {
        assert(!runtime.probe());
        int accepted = accept(listener, nullptr, nullptr);
        char byte;
        assert(accepted >= 0 && read(accepted, &byte, 1) == 0 && !close(accepted));
    }
    assert(!close(listener) && !unlink(runtime.socket_path));
    pid_t writer = fork();
    assert(writer >= 0);
    if (!writer)
    {
        assert(linuxgui::redirect_output(runtime, base));
        assert(write(1, "out\n", 4) == 4 && write(2, "err\n", 4) == 4);
        _exit(0);
    }
    int status = -1;
    assert(waitpid(writer, &status, 0) == writer && status == 0);
    char log_path[160];
    snprintf(log_path, sizeof(log_path), "%s/.xj380-linux-gui/application-%llu.log", base,
             static_cast<unsigned long long>(writer));
    int input = open(log_path, O_RDONLY);
    char logged[16] = {};
    assert(input >= 0 && read(input, logged, sizeof(logged)) == 8 && !strcmp(logged, "out\nerr\n"));
    assert(!close(input) && !unlink(log_path));
    snprintf(log_path, sizeof(log_path), "%s/.xj380-linux-gui/application-%llu.log", base,
             static_cast<unsigned long long>(getpid()));
    assert(!symlink("/dev/null", log_path) && !linuxgui::redirect_output(runtime, base));
    assert(!unlink(log_path));
    char log_directory[160];
    snprintf(log_directory, sizeof(log_directory), "%s/.xj380-linux-gui", base);
    assert(!lstat(log_directory, &information) && (information.st_mode & 0777) == 0700);
    assert(!chmod(log_directory, 0770) && !linuxgui::redirect_output(runtime, base));
    assert(!chmod(log_directory, 0700) && !rmdir(log_directory));
    assert(!symlink(base, log_directory) && !linuxgui::redirect_output(runtime, base));
    assert(!unlink(log_directory));
    assert(!chmod(runtime.directory, 0770) && runtime.prepare() == -EACCES);
    assert(!chmod(runtime.directory, 0700) && !rmdir(runtime.directory));
    assert(!symlink(base, runtime.directory) && runtime.prepare() == -EACCES);
    assert(!unlink(runtime.directory));
    linuxgui::Runtime wrong(uid == 0 ? 1U : 0U, base);
    assert(!mkdir(wrong.directory, 0700) && wrong.prepare() == -EACCES);
    listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(listener >= 0);
    strcpy(address.sun_path, wrong.socket_path);
    assert(!bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) && !listen(listener, 8));
    assert(wrong.probe() == -EACCES); // A reachable socket is insufficient without matching peer credentials.
    int accepted = accept(listener, nullptr, nullptr);
    char byte;
    assert(accepted >= 0 && read(accepted, &byte, 1) == 0 && !close(accepted));
    assert(!close(listener) && !unlink(wrong.socket_path));
    assert(!rmdir(wrong.directory) && !rmdir(base));
    char long_base[256]; memset(long_base, 'x', sizeof(long_base) - 1); long_base[255] = 0;
    linuxgui::Runtime oversized(uid, long_base);
    assert(oversized.prepare() == -ENAMETOOLONG && oversized.probe() == -ENAMETOOLONG);
    puts("Linux GUI runtime: private directory, symlink/owner/mode rejection, real peer credentials and FD close PASS");
}
