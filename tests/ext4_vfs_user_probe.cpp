// SPDX-License-Identifier: Apache-2.0
// Disposable user ELF: exercise the ordinary POSIX syscall path, not kernel VFS calls.
#include <x3api.h>
#include <libsys.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/xattr.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <unistd.h>
#include <xposix/syscall_ret.h>

static unsigned failures;
static const char *MAIN = "/__ext4_vfs_a/user-main";
static const char *FINAL = "/__ext4_vfs_a/user-final";
static const char *AT_SOURCE = "/__ext4_vfs_a/user-at-source";
static const char *AT_FINAL = "/__ext4_vfs_a/user-at-final";
static const char *REMOVE = "/__ext4_vfs_a/user-remove";
static const char *MISSING = "/__ext4_vfs_a/user-missing";
static const char *CROSS = "/__ext4_vfs_b/user-exdev-keep";
static const char SEED[] = "user-seed";
static const char POSITIONAL[] = "user-pwrite";
static const char TAIL[] = "after-tail-zero";
static const char AT_PAYLOAD[] = "renameat-user";
static const char CROSS_PAYLOAD[] = "cross-fs-target-must-survive";
static unsigned char expected[12288];

struct File
{
    int value;
    explicit File(int descriptor = -1) : value(descriptor) {}
    ~File() { if (value >= 0) close(value); }
    int finish()
    {
        int descriptor = value;
        value = -1;
        return close(descriptor);
    }
};

static bool check(const char *name, bool passed)
{
    char line[256];
    snprintf(line, sizeof(line), "EXT4_USER %s %s errno=%d\n", passed ? "PASS" : "FAIL", name, errno);
    xapi_OutputSerial(line);
    if (!passed) ++failures;
    return passed;
}

// The current public runtime has no pwrite/umount wrapper. Keep Linux x86_64
// ABI shims in this test only; they still enter the production SYS handlers.
static ssize_t positional_write(int fd, const void *bytes, size_t length, off_t offset)
{
    return (ssize_t)__xposix_ret(enter_syscall(18, fd, (uint64_t)bytes, length, (uint64_t)offset, 0, 0));
}

static int unmount_data()
{
    return (int)__xposix_ret(enter_syscall(SYS_UMOUNT2, (uint64_t)"/__ext4_vfs_a", 0, 0, 0, 0, 0));
}

static bool exact_file(const char *path, const void *bytes, size_t length)
{
    File file(open(path, O_RDONLY));
    if (file.value < 0 || length > sizeof(expected)) return false;
    unsigned char actual[sizeof(expected)];
    struct stat information;
    if (fstat(file.value, &information) || information.st_size != (off_t)length) return false;
    if (read(file.value, actual, length) != (ssize_t)length || memcmp(actual, bytes, length)) return false;
    unsigned char byte;
    return read(file.value, &byte, 1) == 0;
}

static bool create_bytes(const char *path, const char *bytes, size_t length, mode_t mode)
{
    File file(open(path, O_CREAT | O_EXCL | O_RDWR, mode));
    return file.value >= 0 && write(file.value, bytes, length) == (ssize_t)length && fsync(file.value) == 0 &&
           file.finish() == 0;
}

static bool inherited_orphan_lifetime()
{
    const char *path = "/__ext4_vfs_a/user-child-orphan";
    File retained(open(path, O_CREAT | O_EXCL | O_RDWR, 0600));
    if (!check("fork-orphan-create", retained.value >= 0)) return false;
    int control[2];
    if (!check("fork-orphan-pipe", pipe(control) == 0)) return false;
    int child = fork();
    if (child == 0)
    {
        close(control[1]);
        char byte = 0;
        bool valid = read(control[0], &byte, 1) == 1 && byte == 'x';
        struct stat information;
        valid = valid && fstat(retained.value, &information) == 0 && information.st_nlink == 0;
        valid = valid && positional_write(retained.value, "child", 5, 4099) == 5 &&
                ftruncate(retained.value, 8192) == 0 && fsync(retained.value) == 0;
        // Deliberately leave the ext4 FD open: process teardown owns its close.
        _exit(valid ? 0 : 71);
    }
    if (!check("fork-orphan-child", child > 0)) return false;
    close(control[0]);
    if (!check("fork-orphan-unlink", unlink(path) == 0)) return false;
    if (!check("fork-orphan-release-child", write(control[1], "x", 1) == 1)) return false;
    close(control[1]);
    int status = -1;
    if (!check("fork-orphan-wait-and-drain", waitpid(child, &status, 0) == child &&
               WIFEXITED(status) && WEXITSTATUS(status) == 0)) return false;
    struct stat information;
    char actual[5];
    if (!check("fork-orphan-parent-still-valid", fstat(retained.value, &information) == 0 &&
               information.st_nlink == 0 && information.st_size == 8192 &&
               lseek(retained.value, 4099, SEEK_SET) == 4099 && read(retained.value, actual, 5) == 5 &&
               memcmp(actual, "child", 5) == 0)) return false;
    return check("fork-orphan-final-parent-close", retained.finish() == 0);
}

static bool exercise()
{
    File file(open(MAIN, O_CREAT | O_EXCL | O_RDWR, 0600));
    if (!check("open-create", file.value >= 0)) return false;
    struct stat information;
    if (!check("create-mode-0600", fstat(file.value, &information) == 0 &&
               S_ISREG(information.st_mode) && (information.st_mode & 0777) == 0600)) return false;
    char identity[128];
    snprintf(identity, sizeof(identity), "EXT4_USER META uid=%u gid=%u\n", (unsigned)information.st_uid,
             (unsigned)information.st_gid);
    xapi_OutputSerial(identity);
    if (!check("write", write(file.value, SEED, sizeof(SEED) - 1) == (ssize_t)sizeof(SEED) - 1)) return false;
    if (!check("pwrite-grow", positional_write(file.value, POSITIONAL, sizeof(POSITIONAL) - 1, 8197) ==
               (ssize_t)sizeof(POSITIONAL) - 1)) return false;
    if (!check("pwrite-preserves-offset", lseek(file.value, 0, SEEK_CUR) == (off_t)sizeof(SEED) - 1)) return false;
    memset(expected, 0, sizeof(expected));
    memcpy(expected, SEED, sizeof(SEED) - 1);
    memcpy(expected + 8197, POSITIONAL, sizeof(POSITIONAL) - 1);
    if (!check("growth-holes-zero", exact_file(MAIN, expected, 8197 + sizeof(POSITIONAL) - 1))) return false;
    if (!check("seek-before-truncate", lseek(file.value, 1234, SEEK_SET) == 1234)) return false;
    if (!check("ftruncate-shrink", ftruncate(file.value, 5) == 0)) return false;
    if (!check("truncate-shrink-keeps-offset", lseek(file.value, 0, SEEK_CUR) == 1234)) return false;
    if (!check("ftruncate-expand", ftruncate(file.value, sizeof(expected)) == 0)) return false;
    if (!check("truncate-expand-keeps-offset", lseek(file.value, 0, SEEK_CUR) == 1234)) return false;
    memset(expected + 5, 0, sizeof(expected) - 5);
    if (!check("truncate-reexpand-tail-zero", exact_file(MAIN, expected, sizeof(expected)))) return false;
    if (!check("pwrite-after-truncate", positional_write(file.value, TAIL, sizeof(TAIL) - 1, 4099) ==
               (ssize_t)sizeof(TAIL) - 1)) return false;
    memcpy(expected + 4099, TAIL, sizeof(TAIL) - 1);
    if (!check("fsync", fsync(file.value) == 0)) return false;
    if (!check("fdatasync", fdatasync(file.value) == 0)) return false;
    const unsigned char attribute[] = {0, 0x7f, 0x80, 0xff, 'x'};
    unsigned char attribute_read[sizeof(attribute)];
    if (!check("xattr-fset-create", fsetxattr(file.value, "user.persist", attribute, sizeof(attribute), XATTR_CREATE) == 0))
        return false;
    if (!check("xattr-fget-size", fgetxattr(file.value, "user.persist", NULL, 0) == (ssize_t)sizeof(attribute)))
        return false;
    if (!check("xattr-fget-binary", fgetxattr(file.value, "user.persist", attribute_read, sizeof(attribute_read)) ==
               (ssize_t)sizeof(attribute) && !memcmp(attribute, attribute_read, sizeof(attribute)))) return false;
    errno = 0;
    if (!check("xattr-small-buffer-erange", fgetxattr(file.value, "user.persist", attribute_read, 1) == -1 &&
               errno == ERANGE)) return false;
    errno = 0;
    if (!check("xattr-create-existing", fsetxattr(file.value, "user.persist", attribute, sizeof(attribute), XATTR_CREATE) ==
               -1 && errno == EEXIST)) return false;
    errno = 0;
    if (!check("xattr-replace-missing", fsetxattr(file.value, "user.missing", attribute, sizeof(attribute), XATTR_REPLACE) ==
               -1 && errno == ENODATA)) return false;
    errno = 0;
    if (!check("xattr-bad-user-pointer", fsetxattr(file.value, "user.bad", (const void *)1, 4, 0) == -1 &&
               errno == EFAULT)) return false;
    char attribute_names[256];
    ssize_t names = flistxattr(file.value, attribute_names, sizeof(attribute_names));
    if (!check("xattr-list", names > 0 && names <= (ssize_t)sizeof(attribute_names) &&
               !strcmp(attribute_names, "user.persist"))) return false;
    unsigned char large_attribute[3000];
    for (size_t i = 0; i < sizeof(large_attribute); ++i) large_attribute[i] = (unsigned char)(i * 73 + 11);
    if (!check("xattr-external-block", fsetxattr(file.value, "user.large", large_attribute, sizeof(large_attribute), 0) == 0))
        return false;
    if (!check("xattr-remove-external", fremovexattr(file.value, "user.large") == 0)) return false;
    if (!check("chmod-persist", fchmod(file.value, 0640) == 0 && fstat(file.value, &information) == 0 &&
               (information.st_mode & 0777) == 0640 && fchmod(file.value, 0600) == 0)) return false;
    struct timespec times[2] = {{-1, 999999999}, {0x80000000LL, 123456789}};
    if (!check("utimens-nanoseconds-epoch", utimensat(AT_FDCWD, MAIN, times, 0) == 0 &&
               fstat(file.value, &information) == 0 && information.st_atim.tv_sec == -1 &&
               information.st_atim.tv_nsec == 999999999 && information.st_mtim.tv_sec == 0x80000000LL &&
               information.st_mtim.tv_nsec == 123456789)) return false;
    errno = 0;
    void *mapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, file.value, 0);
    bool rejected_map = mapping == MAP_FAILED && errno == EOPNOTSUPP;
    if (mapping != MAP_FAILED) munmap(mapping, 4096);
    if (!check("map-shared-write-explicitly-rejected", rejected_map)) return false;
    if (!check("close-written", file.finish() == 0)) return false;
    {
        File readonly(open(MAIN, O_RDONLY));
        if (!check("open-readonly", readonly.value >= 0)) return false;
        errno = 0;
        if (!check("ftruncate-readonly-ebadf", ftruncate(readonly.value, 1) == -1 && errno == EBADF)) return false;
    }
    if (!check("readonly-ftruncate-preserves-data", exact_file(MAIN, expected, sizeof(expected)))) return false;
    {
        File path(open(MAIN, O_PATH));
        if (!check("open-path", path.value >= 0)) return false;
        errno = 0;
        if (!check("fsync-path-ebadf", fsync(path.value) == -1 && errno == EBADF)) return false;
    }
    if (!check("create-replaced-target", create_bytes(FINAL, "old-target", 10, 0644))) return false;
    if (!check("rename-overwrite", rename(MAIN, FINAL) == 0)) return false;
    if (!check("rename-data-preserved", exact_file(FINAL, expected, sizeof(expected)))) return false;
    if (!check("xattr-survives-rename", getxattr(FINAL, "user.persist", attribute_read, sizeof(attribute_read)) ==
               (ssize_t)sizeof(attribute) && !memcmp(attribute_read, attribute, sizeof(attribute)))) return false;
    const char *hard = "/__ext4_vfs_a/user-hard";
    const char *sym = "/__ext4_vfs_a/user-sym";
    if (!check("hardlink-create", link(FINAL, hard) == 0 && stat(hard, &information) == 0 &&
               information.st_nlink == 2)) return false;
    if (!check("hardlink-data", exact_file(hard, expected, sizeof(expected)))) return false;
    if (!check("hardlink-remove", unlink(hard) == 0 && stat(FINAL, &information) == 0 && information.st_nlink == 1))
        return false;
    if (!check("symlink-create", symlink("user-final", sym) == 0)) return false;
    char link_text[64];
    if (!check("symlink-readlink", readlink(sym, link_text, sizeof(link_text)) == 10 &&
               !memcmp(link_text, "user-final", 10))) return false;
    if (!check("symlink-follow-data", exact_file(sym, expected, sizeof(expected)))) return false;
    errno = 0;
    if (!check("symlink-user-xattr-denied", lsetxattr(sym, "user.forbidden", "x", 1, 0) == -1 && errno == EPERM))
        return false;
    if (!check("xattr-path-empty", setxattr(FINAL, "user.empty", NULL, 0, 0) == 0 &&
               lgetxattr(FINAL, "user.empty", NULL, 0) == 0 && removexattr(FINAL, "user.empty") == 0)) return false;
    if (!check("symlink-remove", unlink(sym) == 0)) return false;
    errno = 0;
    {
        File removed(open(MAIN, O_RDONLY));
        if (!check("rename-old-name-absent", removed.value == -1 && errno == ENOENT)) return false;
    }
    if (!check("create-renameat-source", create_bytes(AT_SOURCE, AT_PAYLOAD, sizeof(AT_PAYLOAD) - 1, 0600)))
        return false;
    {
        File directory(open("/__ext4_vfs_a", O_RDONLY | O_DIRECTORY));
        if (!check("open-directory", directory.value >= 0)) return false;
        if (!check("renameat-relative", renameat(directory.value, "user-at-source", directory.value, "user-at-final") == 0))
            return false;
    }
    if (!check("renameat-data", exact_file(AT_FINAL, AT_PAYLOAD, sizeof(AT_PAYLOAD) - 1))) return false;
    if (!check("create-unlink-file", create_bytes(REMOVE, "remove", 6, 0600))) return false;
    {
        File held(open(REMOVE, O_RDWR));
        if (!check("open-unlink-file", held.value >= 0)) return false;
        struct stat held_information;
        if (!check("stat-before-unlink", fstat(held.value, &held_information) == 0)) return false;
        errno = 0;
        if (!check("unlink-open-file", unlink(REMOVE) == 0 && fstat(held.value, &information) == 0 &&
                   information.st_nlink == 0)) return false;
        {
            File absent(open(REMOVE, O_RDONLY));
            if (!check("open-unlinked-name-enoent", absent.value < 0 && errno == ENOENT)) return false;
        }
        errno = 0;
        if (!check("application-mount-policy-stays-enforced", unmount_data() == -1 && errno == EACCES)) return false;
        char retained[6];
        if (!check("unlinked-fd-still-readable", read(held.value, retained, sizeof(retained)) ==
                   (ssize_t)sizeof(retained) && !memcmp(retained, "remove", sizeof(retained)))) return false;
        if (!check("unlinked-fd-still-writable", lseek(held.value, 1, SEEK_SET) == 1 &&
                   write(held.value, "safe", 4) == 4 && fsync(held.value) == 0)) return false;
        if (!check("unlinked-write-persists", lseek(held.value, 0, SEEK_SET) == 0 &&
                   read(held.value, retained, sizeof(retained)) == (ssize_t)sizeof(retained) &&
                   !memcmp(retained, "rsafee", sizeof(retained)))) return false;
        if (!check("same-name-recreated", create_bytes(REMOVE, "new", 3, 0600) &&
                   stat(REMOVE, &information) == 0 && information.st_ino != held_information.st_ino)) return false;
        if (!check("recreated-data-isolated", exact_file(REMOVE, "new", 3) && lseek(held.value, 0, SEEK_SET) == 0 &&
                   read(held.value, retained, sizeof(retained)) == (ssize_t)sizeof(retained) &&
                   !memcmp(retained, "rsafee", sizeof(retained)))) return false;
        if (!check("close-unlinked-file", held.finish() == 0)) return false;
    }
    if (!check("unlink", unlink(REMOVE) == 0)) return false;
    errno = 0;
    {
        File removed(open(REMOVE, O_RDONLY));
        if (!check("unlink-name-absent", removed.value == -1 && errno == ENOENT)) return false;
    }
    const char *held_source = "/__ext4_vfs_a/user-held-source";
    const char *held_target = "/__ext4_vfs_a/user-held-target";
    if (!check("create-held-rename-fixtures", create_bytes(held_source, "new-source", 10, 0600) &&
               create_bytes(held_target, "old-target", 10, 0600))) return false;
    {
        File old(open(held_target, O_RDWR));
        if (!check("open-held-rename-target", old.value >= 0)) return false;
        if (!check("rename-over-open-target", rename(held_source, held_target) == 0)) return false;
        if (!check("held-target-zero-links", fstat(old.value, &information) == 0 && !information.st_nlink)) return false;
        char old_bytes[10];
        if (!check("held-target-old-bytes", read(old.value, old_bytes, 10) == 10 &&
                   !memcmp(old_bytes, "old-target", 10))) return false;
        if (!check("held-target-write-grow", positional_write(old.value, "tail", 4, 8195) == 4 && fsync(old.value) == 0))
            return false;
        if (!check("held-target-truncate", ftruncate(old.value, 3) == 0 && ftruncate(old.value, 8199) == 0))
            return false;
        if (!check("renamed-target-new-bytes", exact_file(held_target, "new-source", 10))) return false;
        if (!check("held-target-close-reclaims", old.finish() == 0)) return false;
    }
    if (!check("remove-held-rename-target", unlink(held_target) == 0)) return false;
    if (!check("mkdir-user-directory", mkdir("/__ext4_vfs_a/user-dir", 0700) == 0)) return false;
    if (!check("mkdir-user-mode", stat("/__ext4_vfs_a/user-dir", &information) == 0 &&
               S_ISDIR(information.st_mode) && (information.st_mode & 0777) == 0700)) return false;
    if (!check("create-user-directory-child", create_bytes("/__ext4_vfs_a/user-dir/child", "child", 5, 0600)))
        return false;
    errno = 0;
    if (!check("rmdir-nonempty", rmdir("/__ext4_vfs_a/user-dir") == -1 && errno == ENOTEMPTY)) return false;
    if (!check("unlink-directory-child", unlink("/__ext4_vfs_a/user-dir/child") == 0)) return false;
    if (!check("rmdir-user-directory", rmdir("/__ext4_vfs_a/user-dir") == 0)) return false;
    {
        File parent(open("/__ext4_vfs_b", O_RDONLY | O_DIRECTORY));
        if (!check("existing-cross-fs-parent", parent.value >= 0)) return false;
    }
    if (!check("create-cross-fs-target", create_bytes(CROSS, CROSS_PAYLOAD, sizeof(CROSS_PAYLOAD) - 1, 0600)))
        return false;
    errno = 0;
    if (!check("rename-cross-fs-exdev", rename(FINAL, CROSS) == -1 && errno == EXDEV)) return false;
    if (!check("rename-cross-fs-keeps-target", exact_file(CROSS, CROSS_PAYLOAD, sizeof(CROSS_PAYLOAD) - 1)))
        return false;
    if (!check("rename-cross-fs-keeps-source", exact_file(FINAL, expected, sizeof(expected)))) return false;
    errno = 0;
    if (!check("renameat-cross-fs-exdev", renameat(AT_FDCWD, FINAL, AT_FDCWD, CROSS) == -1 && errno == EXDEV))
        return false;
    if (!check("renameat-cross-fs-keeps-target", exact_file(CROSS, CROSS_PAYLOAD, sizeof(CROSS_PAYLOAD) - 1)))
        return false;
    errno = 0;
    if (!check("rename-missing-enoent", rename(MISSING, FINAL) == -1 && errno == ENOENT)) return false;
    if (!check("failed-rename-keeps-target", exact_file(FINAL, expected, sizeof(expected)))) return false;
    errno = 0;
    {
        File exclusive(open(FINAL, O_CREAT | O_EXCL | O_RDWR, 0600));
        if (!check("open-exclusive-eexist", exclusive.value == -1 && errno == EEXIST)) return false;
    }
    if (!check("failed-exclusive-keeps-target", exact_file(FINAL, expected, sizeof(expected)))) return false;
    if (!check("remove-cross-fs-fixture", unlink(CROSS) == 0)) return false;
    if (!inherited_orphan_lifetime()) return false;
    return true;
}

extern "C" int main(int, char **, char **)
{
    exercise();
    errno = 0;
    check("application-umount-denied", unmount_data() == -1 && errno == EACCES);
    // Applications retain their ordinary privilege level. A trusted test-only
    // kernel worker observes this flushed marker and performs clean unmount.
    check("finished-marker-flushed", create_bytes("/__ext4_vfs_a/user-finished", "PASS\n", 5, 0600));
    char line[96];
    snprintf(line, sizeof(line), "EXT4_USER DONE %s failures=%u\n", failures ? "FAIL" : "PASS", failures);
    xapi_OutputSerial(line);
    return failures ? 1 : 0;
}
