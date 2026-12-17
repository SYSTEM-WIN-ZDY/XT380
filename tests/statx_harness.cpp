// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
constexpr size_t USER_PATH_MAX = 4096;
int path_calls = 0;
static uint64_t fault(int error) { return uint64_t(-int64_t(error)); }
int copy_string_from_user(char **out, const char *in, size_t)
{
    if (uintptr_t(in) < 4096) return -EFAULT;
    *out = strdup(in);
    return 0;
}
struct Node {} node;
struct fd_file_handle { Node *node; } handle{&node};
struct FdOperation
{
    int acquire(int fd) { return fd == 7 ? 0 : -EBADF; }
    fd_file_handle *get() { return &handle; }
};
uint64_t fill_stat_from_node(Node *, struct stat *out)
{
    memset(out, 0, sizeof(*out));
    out->st_ino = 7; out->st_size = 123; out->st_mode = S_IFREG | 0600;
    out->st_mtim = {42, 123};
    return 0;
}

static uint64_t stat_path_at(int dirfd, char *path, bool follow, struct stat *out)
{
    ++path_calls;
    if (dirfd != AT_FDCWD && dirfd != 8) return fault(ENOTDIR);
    fill_stat_from_node(&node, out);
    const bool cwd = !path || !*path;
    out->st_ino  = cwd ? 22 : 33;
    out->st_mode = cwd ? S_IFDIR : (follow ? S_IFREG : S_IFLNK);
    return 0;
}

void *current_user_pagedir() { return nullptr; }
bool copy_to_user_pagedir(void *, void *to, const void *from, size_t size)
{
    if (uintptr_t(to) < 4096) return false;
    memcpy(to, from, size); return true;
}
#define SYSCALL_FAULT_(error) fault(error)
#define sys_(name, ...) uint64_t sys_##name(__VA_ARGS__)
#include "statx.inc"

int main()
{
    static_assert(sizeof(struct statx) == 256);
    struct statx info;
    char empty[] = "", path[] = "file";
    assert(!sys_statx(7, empty, AT_EMPTY_PATH, STATX_BASIC_STATS | STATX_BTIME, &info));
    assert(info.stx_ino == 7 && info.stx_size == 123 && info.stx_mtime.tv_nsec == 123 && path_calls == 0);
    assert(!(info.stx_mask & STATX_BTIME) && (info.stx_mask & STATX_SIZE));
    assert(!sys_statx(7, nullptr, AT_EMPTY_PATH, STATX_BASIC_STATS, &info));
    assert(!sys_statx(AT_FDCWD, empty, AT_EMPTY_PATH, STATX_BASIC_STATS, &info) && info.stx_ino == 22);
    assert(!sys_statx(AT_FDCWD, nullptr, AT_EMPTY_PATH, STATX_BASIC_STATS, &info) && info.stx_ino == 22);
    assert(!sys_statx(8, path, 0, STATX_BASIC_STATS, &info) && info.stx_ino == 33 && S_ISREG(info.stx_mode));
    assert(!sys_statx(8, path, AT_SYMLINK_NOFOLLOW | 0x800, STATX_BASIC_STATS, &info));
    assert(S_ISLNK(info.stx_mode));
    assert(sys_statx(7, empty, 0, STATX_SIZE, &info) == fault(ENOENT));
    assert(sys_statx(3, empty, AT_EMPTY_PATH, STATX_SIZE, &info) == fault(EBADF));
    assert(sys_statx(7, path, 0, STATX_SIZE, &info) == fault(ENOTDIR));
    assert(sys_statx(7, nullptr, 0, STATX_SIZE, &info) == fault(EFAULT));
    assert(sys_statx(7, reinterpret_cast<char *>(1), AT_EMPTY_PATH, STATX_SIZE, &info) == fault(EFAULT));
    assert(sys_statx(7, empty, AT_EMPTY_PATH, STATX_SIZE, reinterpret_cast<struct statx *>(1)) == fault(EFAULT));
    assert(sys_statx(7, empty, AT_EMPTY_PATH | 0x6000, STATX_SIZE, &info) == fault(EINVAL));
    assert(sys_statx(7, empty, AT_EMPTY_PATH, 0x80000000, &info) == fault(EINVAL));
}
