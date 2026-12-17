// SPDX-License-Identifier: Apache-2.0
// Disposable ordinary user ELF: exercise real home-directory rename policies.
#include <x3api.h>
#include <libsys.h>
#include <xtuiapi.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

static unsigned failures;
static char username[] = "rootprobe";
static char password[] = "RootProbe123";
static const char source[] = "/users/rootprobe/source.txt";
static const char target[] = "/users/rootprobe/renamed.txt";
static const char replacement[] = "/users/rootprobe/replacement.txt";

static bool check(const char *name, bool result)
{
    char message[192];
    snprintf(message, sizeof(message), "EXT4_ROOT_USER %s %s errno=%d\n", result ? "PASS" : "FAIL", name, errno);
    xapi_OutputSerial(message);
    if (!result) ++failures;
    return result;
}

static bool create_file(const char *path, const char *data, size_t size)
{
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0) return false;
    bool success = write(fd, data, size) == (ssize_t)size && fsync(fd) == 0;
    return close(fd) == 0 && success;
}

static bool file_lifecycle()
{
    const char *path = "/users/rootprobe/lifecycle.tmp";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (!check("create-read-write", fd >= 0)) return false;
    if (!check("write-and-sparse-growth", write(fd, "abcdefgh", 8) == 8 && lseek(fd, 20037, SEEK_SET) == 20037 &&
               write(fd, "tail", 4) == 4 && fsync(fd) == 0)) return false;
    struct stat metadata;
    if (!check("growth-size-and-mode", fstat(fd, &metadata) == 0 && metadata.st_size == 20041 &&
               (metadata.st_mode & 0777) == 0600)) return false;
    char buffer[32];
    if (!check("sparse-hole-read", lseek(fd, 20005, SEEK_SET) == 20005 &&
               read(fd, buffer, sizeof(buffer)) == sizeof(buffer))) return false;
    bool zero = true;
    for (size_t i = 0; i < sizeof(buffer); ++i) zero = zero && buffer[i] == 0;
    if (!check("sparse-hole-bytes", zero)) return false;
    if (!check("truncate-and-reextend", ftruncate(fd, 5) == 0 && ftruncate(fd, 5000) == 0 && fsync(fd) == 0 &&
               fstat(fd, &metadata) == 0 && metadata.st_size == 5000)) return false;
    if (!check("truncate-retains-prefix", lseek(fd, 0, SEEK_SET) == 0 && read(fd, buffer, 8) == 8 &&
               !memcmp(buffer, "abcde\0\0\0", 8))) return false;
    if (!check("unlink-open-file", unlink(path) == 0 && stat(path, &metadata) == -1 && errno == ENOENT &&
               fstat(fd, &metadata) == 0 && metadata.st_nlink == 0 && metadata.st_size == 5000)) return false;
    if (!check("write-unlinked-file", lseek(fd, 0, SEEK_SET) == 0 && write(fd, "held", 4) == 4 && fsync(fd) == 0 &&
               lseek(fd, 0, SEEK_SET) == 0 && read(fd, buffer, 4) == 4 && !memcmp(buffer, "held", 4))) return false;
    return check("final-close-unlinked-file", close(fd) == 0);
}

static bool exercise()
{
    // The public runtime has no statfs wrapper. Exercise its real Linux ABI;
    // the generously sized output buffer includes the complete kernel record.
    uint64_t filesystem[32] = {};
    uint64_t status = enter_syscall(137, (uint64_t)"/", (uint64_t)filesystem, 0, 0, 0, 0);
    if (!check("real-ext4-system-root", status == 0 && filesystem[0] == 0xef53)) return false;
    if (!check("fresh-account", xapi_UserOobeRequired() && (INT64)xapi_UserCreateFirst(username, password) == 0 &&
               (INT64)xapi_UserLogin(username, password) == 0)) return false;
    if (!file_lifecycle()) return false;
    if (!check("create-in-protected-ancestor-home", create_file(source, "old-data", 8))) return false;
    int original = open(source, O_RDONLY);
    if (!check("open-original", original >= 0)) return false;
    if (!check("rename-within-home", rename(source, target) == 0)) return false;
    struct stat metadata;
    if (!check("rename-source-absent", stat(source, &metadata) == -1 && errno == ENOENT)) return false;
    if (!check("create-replacement", create_file(replacement, "new-data", 8))) return false;
    if (!check("rename-over-open-target-in-home", rename(replacement, target) == 0)) return false;
    char buffer[8];
    if (!check("old-fd-retains-data-and-zero-links", fstat(original, &metadata) == 0 && !metadata.st_nlink &&
               read(original, buffer, sizeof(buffer)) == sizeof(buffer) && !memcmp(buffer, "old-data", 8))) return false;
    if (!check("old-fd-final-close-reclaims", close(original) == 0)) return false;
    int current = open(target, O_RDONLY);
    if (!check("new-path-retains-new-data", current >= 0 && read(current, buffer, sizeof(buffer)) == sizeof(buffer) &&
               !memcmp(buffer, "new-data", 8) && close(current) == 0)) return false;
    errno = 0;
    if (!check("home-anchor-rename-refused", rename("/users/rootprobe", "/users/rootprobe-moved") == -1 &&
               errno == EACCES)) return false;
    errno = 0;
    if (!check("private-ime-target-refused", rename(target, "/users/rootprobe/ime/forbidden.txt") == -1)) return false;
    if (!check("failed-rename-keeps-source", stat(target, &metadata) == 0 && metadata.st_size == 8)) return false;
    return true;
}

extern "C" int main(int, char **, char **)
{
    exercise();
    check("completion-marker", create_file("/users/rootprobe/finished.ok", failures ? "FAIL\n" : "PASS\n", 5));
    char message[96];
    snprintf(message, sizeof(message), "EXT4_ROOT_USER DONE %s failures=%u\n", failures ? "FAIL" : "PASS", failures);
    xapi_OutputSerial(message);
    return failures ? 1 : 0;
}
