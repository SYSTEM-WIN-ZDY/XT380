// SPDX-License-Identifier: Apache-2.0
// Ordinary native userspace ELF, installed only in the disposable QEMU image.
#include <errno.h>
#include <fcntl.h>
#include <libsys.h>
#include <permission_types.h>
#include <sys/stat.h>
#include <xmount.h>

using Word = unsigned long long;
static unsigned       failures, assertions;
static unsigned char  buffer[5000];
static XMountPoint    points[XMOUNT_MAX_POINTS];
static constexpr char Local[]    = "/mnt/iso-local";
static constexpr char LongName[] = "Mixed-中文-long-name-long-name-long-name-long-name-long-name-long-name-long-name-"
                                   "long-name-long-name-long-name-long-name-long-name-long-name-long-name-long-name-"
                                   "long-name-long-name-long-name-.txt";

extern "C" void *memset(void *out, int value, size_t bytes)
{
    auto *data = static_cast<volatile unsigned char *>(out);
    for (size_t i = 0; i < bytes; ++i)
        data[i] = value;
    return out;
}

static long call(Word number, Word a = 0, Word b = 0, Word c = 0, Word d = 0, Word e = 0)
{
    register Word r10 asm("r10") = d;
    register Word r8 asm("r8")   = e;
    asm volatile("syscall" : "+a"(number) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8) : "rcx", "r11", "cc", "memory");
    return long(number);
}

static unsigned length(const char *s)
{
    unsigned n = 0;
    while (s[n])
        ++n;
    return n;
}
static bool equal(const char *a, const char *b, unsigned n)
{
    for (unsigned i = 0; i < n; ++i)
        if (a[i] != b[i]) return false;
    return true;
}
static void text(const char *s)
{
    call(XAPI_OUTPUT_SERIAL, Word(s));
}
static void number(long value)
{
    char     digits[24];
    unsigned n         = 0;
    Word     magnitude = value < 0 ? Word(0) - Word(value) : Word(value);
    digits[23]         = 0;
    do
    {
        digits[22 - n++]  = char('0' + magnitude % 10);
        magnitude        /= 10;
    } while (magnitude);
    if (value < 0) digits[22 - n++] = '-';
    text(digits + 23 - n);
}
static void check(const char *name, bool passed, long detail = 0)
{
    ++assertions;
    char     line[192];
    unsigned used   = 0;
    auto     append = [&](const char *s) {
        while (*s && used + 1 < sizeof(line))
            line[used++] = *s++;
    };
    append(passed ? "ISO9660_USER PASS " : "ISO9660_USER FAIL ");
    append(name);
    append(" result=");
    if (detail < 0) line[used++] = '-';
    Word     magnitude = detail < 0 ? Word(0) - Word(detail) : Word(detail);
    char     digits[24];
    unsigned count = 0;
    do
    {
        digits[count++]  = char('0' + magnitude % 10);
        magnitude       /= 10;
    } while (magnitude);
    while (count)
        line[used++] = digits[--count];
    line[used++] = '\n';
    line[used]   = 0;
    text(line);
    if (!passed) ++failures;
}
static void join(char *out, const char *base, const char *name)
{
    unsigned n = 0;
    while (*base)
        out[n++] = *base++;
    out[n++] = '/';
    while (*name)
        out[n++] = *name++;
    out[n] = 0;
}
static long open_file(const char *path, unsigned flags = O_RDONLY)
{
    return call(SYS_OPEN, Word(path), flags, 0644);
}
static void close_file(long fd)
{
    if (fd >= 0) call(SYS_CLOSE, fd);
}
static long mount(const char *source, const char *point)
{
    long result = -EBUSY;
    for (unsigned retry = 0; retry < 2000 && result == -EBUSY; ++retry)
    {
        result = call(SYS_MOUNT, Word(source), Word(point), Word("iso9660"), 1);
        if (result == -EBUSY) call(XAPI_SLEEP, 1);
    }
    return result;
}
static long unmount(const char *point)
{
    long result = -EBUSY;
    for (unsigned retry = 0; retry < 2000 && result == -EBUSY; ++retry)
    {
        result = call(SYS_UMOUNT2, Word(point));
        if (result == -EBUSY) call(XAPI_SLEEP, 1);
    }
    return result;
}
static bool pattern(long fd, unsigned offset = 2039)
{
    if (fd < 0 || call(17, fd, Word(buffer), sizeof(buffer), offset) != sizeof(buffer)) return false;
    for (unsigned i = 0; i < sizeof(buffer); ++i)
        if (buffer[i] != static_cast<unsigned char>((offset + i) * 79 + 17)) return false;
    return true;
}
static void content(const char *path, const char *expected)
{
    long fd    = open_file(path);
    long bytes = fd < 0 ? fd : call(SYS_READ, fd, Word(buffer), sizeof(buffer));
    check("content", bytes == length(expected) && equal(reinterpret_cast<char *>(buffer), expected, length(expected)),
          bytes);
    close_file(fd);
}
static void ridge(const char *base, bool local)
{
    char path[1024];
    join(path, base, LongName);
    struct stat info   = {};
    long        result = call(SYS_STAT, Word(path), Word(&info));
    check("rr-posix-metadata",
          !result && info.st_mode == 0100640 && info.st_uid == 123 && info.st_gid == 456 && info.st_size == 12000 &&
              info.st_nlink == 2 && info.st_ino && info.st_blksize == 2048,
          result);
    check("rr-timestamps", info.st_mtim.tv_sec == 1700000002 && info.st_atim.tv_sec == 1700000001);
    long fd = open_file(path);
    check("rr-long-name-multiblock-read", pattern(fd), fd);
    check("rr-busy-unmount", call(SYS_UMOUNT2, Word(base)) == -EBUSY);
    check("rr-read-after-busy-unmount", pattern(fd, 100));
    close_file(fd);
    struct stat other = {};
    join(path, base, "hard-link");
    result = call(SYS_STAT, Word(path), Word(&other));
    check("rr-hard-link-identity",
          !result && other.st_ino == info.st_ino && other.st_dev == info.st_dev && other.st_nlink == 2, result);
    join(path, base, "relative-link");
    result = call(SYS_READLINK, Word(path), Word(buffer), sizeof(buffer));
    check("rr-readlink",
          result == length(LongName) && equal(reinterpret_cast<char *>(buffer), LongName, length(LongName)), result);
    result = call(SYS_LSTAT, Word(path), Word(&other));
    check("rr-lstat-symlink", !result && S_ISLNK(other.st_mode) && other.st_size == length(LongName), result);
    fd = open_file(path);
    check("rr-follow-relative-link", pattern(fd), fd);
    close_file(fd);
    if (local)
    {
        join(path, base, "absolute-link");
        fd = open_file(path);
        check("rr-follow-absolute-link", pattern(fd), fd);
        close_file(fd);
    }
    join(
        path, base,
        "level-0/level-1/level-2/level-3/level-4/level-5/level-6/level-7/level-8/level-9/level-10/level-11/inside.txt");
    content(path, "deep directory\n");
    join(path, base,
         "directory-link/level-1/level-2/level-3/level-4/level-5/level-6/level-7/level-8/level-9/level-10/level-11/"
         "inside.txt");
    content(path, "deep directory\n");
    join(path, base, "cycle-a");
    fd = open_file(path);
    check("rr-link-cycle-refused", fd < 0, fd);
    close_file(fd);
    join(path, base, "named-pipe");
    result = call(SYS_LSTAT, Word(path), Word(&other));
    check("rr-special-file-stat", !result && S_ISFIFO(other.st_mode), result);
    fd     = open_file(path);
    result = fd < 0 ? fd : call(SYS_READ, fd, Word(buffer), 1);
    check("rr-special-file-has-no-active-endpoint", result == -EOPNOTSUPP || result == 0, result);
    close_file(fd);
    join(path, base, LongName);
    check("rr-open-write-erofs", open_file(path, O_WRONLY) == -EROFS);
    result = open_file(path, O_WRONLY | O_TRUNC);
    check("rr-truncate-open-erofs", result == -EROFS, result);
    close_file(result);
    check("rr-chmod-erofs", call(SYS_CHMOD, Word(path), 0777) == -EROFS);
    check("rr-unlink-erofs", call(SYS_UNLINK, Word(path)) == -EROFS);
    join(path, base, "new-file");
    result = open_file(path, O_WRONLY | O_CREAT);
    check("rr-create-erofs", result == -EROFS, result);
    close_file(result);
    check("rr-mkdir-erofs", call(SYS_MKDIR, Word(path), 0755) == -EROFS);
}

extern "C" [[noreturn]] __attribute__((force_align_arg_pointer)) void _start()
{
    text("ISO9660_USER START\n");
    const char *mount_points[] = {Local, "/mnt/iso-alias", "/mnt/iso-inner", "/mnt/iso-command"};
    for (const char *point : mount_points)
        call(SYS_MKDIR, Word(point), 0755);
    long result = mount("/apps/iso9660-test/rr.iso", Local);
    check("mount-local-rr-file", !result, result);
    if (!result)
    {
        XMountInfo usage   = {};
        long       queried = call(XAPI_QUERY_MOUNT_INFO, Word(Local), Word(&usage));
        check("local-mount-info-readonly",
              !queried && (usage.flags & XMOUNT_READ_ONLY) && equal(usage.filesystem, "iso9660", 8));
        ridge(Local, true);
        result = call(SYS_MOUNT, Word("/apps/iso9660-test/alias.iso"), Word("/mnt/iso-alias"), Word("iso9660"), 1);
        check("duplicate-source-alias-ebusy", result == -EBUSY, result);
        result = mount("/mnt/iso-local/inner.iso", "/mnt/iso-inner");
        check("mount-iso-file-inside-iso", !result, result);
        if (!result)
        {
            content("/mnt/iso-inner/nested/inside.txt", "nested\n");
            check("backing-filesystem-cannot-unmount", call(SYS_UMOUNT2, Word(Local)) == -EBUSY);
            check("unmount-inner-releases-backing-reference", unmount("/mnt/iso-inner") == 0);
        }
        long     count   = call(XAPI_ENUM_MOUNT_POINTS, Word(points), XMOUNT_MAX_POINTS);
        unsigned optical = 0;
        for (long i = 0; i < count; ++i)
        {
            if (equal(points[i].path, Local, length(Local) + 1)) continue;
            char path[1400];
            join(path, points[i].path, LongName);
            long fd = open_file(path);
            if (fd < 0) continue;
            close_file(fd);
            ++optical;
            ridge(points[i].path, false);
        }
        check("one-real-rock-ridge-optical-volume", optical == 1, optical);
        check("unmount-local-file", unmount(Local) == 0);
        check("remount-local-file", mount("/apps/iso9660-test/rr.iso", Local) == 0);
        check("second-local-unmount", unmount(Local) == 0);
    }
    for (unsigned retry = 0; retry < 20; ++retry)
    {
        result = mount("/apps/iso9660-test/malformed.iso", Local);
        if (result != -EIO) break;
    }
    check("malformed-files-release-all-mount-slots", result == -EIO, result);
    result = mount("/apps/iso9660-test/plain.iso", Local);
    check("mount-local-plain-file", !result, result);
    if (!result)
    {
        long fd = open_file("/mnt/iso-local/hello.txt");
        check("local-plain-pattern", pattern(fd), fd);
        close_file(fd);
        check("unmount-local-plain", !unmount(Local));
    }
    result = mount("/apps/iso9660-test/joliet.iso", Local);
    check("mount-local-joliet-file", !result, result);
    if (!result)
    {
        long fd = open_file("/mnt/iso-local/中文文件.txt");
        check("local-joliet-pattern", pattern(fd), fd);
        close_file(fd);
        check("unmount-local-joliet", !unmount(Local));
    }
    char  program[]   = "/apps/system/mountiso/mountiso.elf";
    char *arguments[] = {program, const_cast<char *>("/apps/iso9660-test/plain.iso"),
                         const_cast<char *>("/mnt/iso-command"), nullptr};
    long  child       = call(XAPI_SPAWN_INHERITED, Word(program), Word(arguments));
    int   status      = -1;
    long  waited      = child > 0 ? call(SYS_WAIT4, child, Word(&status), 0) : child;
    check("mountiso-command", child > 0 && waited == child && !status, status);
    if (child > 0 && waited == child && !status)
    {
        content("/mnt/iso-command/nested/inside.txt", "nested\n");
        char *unmount_args[] = {program, const_cast<char *>("-u"), const_cast<char *>("/mnt/iso-command"), nullptr};
        child                = call(XAPI_SPAWN_INHERITED, Word(program), Word(unmount_args));
        status               = -1;
        waited               = child > 0 ? call(SYS_WAIT4, child, Word(&status), 0) : child;
        check("mountiso-unmount-command", child > 0 && waited == child && !status, status);
    }
    result = call(SYS_MOUNT, Word("/apps/iso9660-test/plain.iso"), Word(Local), Word("iso9660"), 8192);
    check("mount-move-flag-unsupported", result == -EOPNOTSUPP, result);
    result = call(XAPI_LIFT_PERMISSIONS, XUT_Visitor);
    check("drop-to-visitor", !result, result);
    result = call(SYS_MOUNT, Word("/apps/iso9660-test/plain.iso"), Word(Local), Word("iso9660"), 1);
    check("visitor-cannot-mount", result == -EACCES, result);
    result = call(SYS_UMOUNT2, Word(Local));
    check("visitor-cannot-unmount", result == -EACCES, result);
    text("ISO9660_USER assertions=");
    number(assertions);
    text(" failures=");
    number(failures);
    text("\n");
    text(failures ? "ISO9660_USER DONE FAIL\n" : "ISO9660_USER DONE PASS\n");
    // Leave the guest running so the independent kernel concurrency probe can finish.
    call(SYS_EXIT_GROUP, failures ? 1 : 0);
    for (;;)
        asm volatile("pause");
}
