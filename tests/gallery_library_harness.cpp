#include "../user/gallery/library.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace gallery;

static bool        fail_rename, fail_sync, fail_write, fail_cleanup;
static unsigned    short_writes, directory_opens;
static bool        collide_trash_slot;
static std::string collided_slot;

extern "C" ssize_t __real_write(int, const void *, size_t);
extern "C" int     __real_rename(const char *, const char *);
extern "C" int     __real_fsync(int);
extern "C" int     __real_unlink(const char *);
extern "C" DIR    *__real_opendir(const char *);
extern "C" int     __real_mkdir(const char *, mode_t);

extern "C" int __wrap_mkdir(const char *path, mode_t mode)
{
    int result = __real_mkdir(path, mode);
    if (result != 0 && errno == EEXIST)
    {
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
    }
    if (result == 0 && collide_trash_slot && strstr(path, "/.gallery/trash/"))
    {
        collide_trash_slot = false;
        collided_slot      = path;
        for (const char *name : {"origin", "keep.png"})
        {
            std::string file = collided_slot + "/" + name;
            int         fd   = open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
            assert(fd >= 0 && __real_write(fd, "older slot", 10) == 10);
            close(fd);
        }
    }
    return result;
}

extern "C" ssize_t __wrap_write(int fd, const void *bytes, size_t length)
{
    if (short_writes)
    {
        --short_writes;
        if (short_writes == 1)
        {
            errno = EINTR;
            return -1;
        }
        return __real_write(fd, bytes, length > 3 ? 3 : length);
    }
    if (fail_write)
    {
        errno = ENOSPC;
        return -1;
    }
    return __real_write(fd, bytes, length);
}

extern "C" int __wrap_rename(const char *from, const char *to)
{
    // Exercise XJ380's destructive-destination rename semantics on the host.
    struct stat st;
    if (lstat(to, &st) == 0)
    {
        if (S_ISDIR(st.st_mode))
            rmdir(to);
        else
            __real_unlink(to);
    }
    if (fail_rename)
    {
        errno = EIO;
        return -1;
    }
    return __real_rename(from, to);
}

extern "C" int __wrap_fsync(int fd)
{
    if (fail_sync)
    {
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

extern "C" int __wrap_unlink(const char *path)
{
    if (fail_cleanup && strstr(path, ".tmp"))
    {
        errno = EACCES;
        return -1;
    }
    return __real_unlink(path);
}

extern "C" DIR *__wrap_opendir(const char *path)
{
    ++directory_opens;
    return __real_opendir(path);
}

struct Grants
{
    unsigned allowed, requests;
    bool     external;
    unsigned source_requests;
};

static int album_permission(void *context, unsigned access)
{
    Grants &grants   = *(Grants *)context;
    grants.requests |= access;
    return (access & grants.allowed) == access ? 0 : -EACCES;
}

static int source_permission(void *context, const char *)
{
    Grants &grants = *(Grants *)context;
    ++grants.source_requests;
    return grants.external ? 0 : -EACCES;
}

static void put(const std::string &path, const std::string &content)
{
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(__real_write(fd, content.data(), content.size()) == (ssize_t)content.size());
    assert(close(fd) == 0);
}

static std::string get(const std::string &path)
{
    int fd = open(path.c_str(), O_RDONLY);
    assert(fd >= 0);
    char    buffer[4096];
    ssize_t n = read(fd, buffer, sizeof(buffer));
    assert(n >= 0);
    close(fd);
    return std::string(buffer, (size_t)n);
}

static bool exists(const std::string &path)
{
    struct stat st;
    return lstat(path.c_str(), &st) == 0;
}

static void scan(Library &library, bool deleted = false)
{
    assert(library.begin_scan(deleted) == 0);
    unsigned iterations = 0;
    while (library.scanning())
    {
        library.scan_step(2);
        assert(++iterations < 100000);
    }
    assert(library.error == 0);
}

static int find(Library &library, const char *name)
{
    for (unsigned i = 0; i < library.count(); ++i)
        if (!strcmp(library.item(i).name(), name)) return (int)i;
    return -1;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::string base = argv[1], root = base + "/library", outside = base + "/outside";
    assert(mkdir(root.c_str(), 0700) == 0);
    assert(mkdir(outside.c_str(), 0700) == 0);
    put(root + "/海边.JPG", "original-photo");
    put(root + "/10.png", "ten");
    put(root + "/2.png", "two");
    put(root + "/.hidden.png", "hidden");
    put(root + "/notes.txt", "not an image");
    put(outside + "/secret.jpg", "other account");
    assert(symlink(outside.c_str(), (root + "/alias").c_str()) == 0);
    assert(symlink((outside + "/secret.jpg").c_str(), (root + "/linked.jpg").c_str()) == 0);

    Grants  grants = {0, 0, false, 0};
    Library library;
    assert(library.initialize(root.c_str(), {&grants, album_permission, source_permission}));
    directory_opens = 0;
    assert(library.begin_scan(false) == -EACCES);
    assert(library.count() == 0 && directory_opens == 0);
    grants.allowed = ACCESS_READ;
    scan(library);
    assert(library.count() == 3 && find(library, "海边.JPG") >= 0);
    assert(find(library, "secret.jpg") < 0 && find(library, "linked.jpg") < 0);
    assert(matches_name("2026-海边-01.JpG", "海边"));
    char date[32];
    assert(format_date(0, date, sizeof(date)) && !strcmp(date, "1970-01-01"));
    assert(format_date(-1, date, sizeof(date)) && !strcmp(date, "1969-12-31"));
    assert(format_date(951782400, date, sizeof(date)) && !strcmp(date, "2000-02-29"));
    assert(!format_date(INT64_MAX, date, sizeof(date)));
    assert(matches_name("2026-海边-01.JpG", ".jpg"));
    assert(!matches_name("2026-海边-01.JpG", "山"));
    assert(direct_child("旅行/a.jpg", "旅行") && !direct_child("旅行/北京/a.jpg", "旅行"));
    for (const char *bad : {"", ".", "..", ".gallery", "a/b", "a\\b", "bad.", "a:b", "a?b", "bad "})
        assert(!valid_name(bad));
    for (const char *bad : {"../escape.jpg", "a/../b.png", "/absolute.png", ".gallery/trash/x.jpg", "a//b.jpg"})
        assert(!valid_relative(bad));

    int photo = find(library, "海边.JPG");
    assert(library.create_album("", "旅行") == -EACCES);
    assert(library.rename_item(library.item(photo), "renamed.jpg") == -EACCES);
    assert(library.trash_item(library.item(photo)) == -EACCES);
    char created[PATH_BYTES];
    assert(library.import_file((outside + "/secret.jpg").c_str(), "", created) == -EACCES);
    assert(grants.source_requests == 0 && get(root + "/海边.JPG") == "original-photo");

    grants.allowed = ACCESS_READ | ACCESS_WRITE;
    assert(library.create_album("", "旅行") == 0);
    assert(library.create_album("", "旅行") == -EEXIST);
    assert(library.create_album("旅行", "北京") == 0);
    assert(library.import_file((outside + "/secret.jpg").c_str(), "", created) == -EACCES);
    assert(!exists(root + "/secret.jpg"));
    grants.allowed = ACCESS_READ | ACCESS_WRITE | ACCESS_REMOVE;
    assert(library.import_file((outside + "/secret.jpg").c_str(), "", created) == -EACCES);
    assert(grants.source_requests == 1 && !exists(root + "/secret.jpg"));
    grants.external = true;
    short_writes    = 4;
    assert(library.import_file((outside + "/secret.jpg").c_str(), "旅行", created) == 0);
    assert(!strcmp(created, "旅行/secret.jpg"));
    assert(get(root + "/旅行/secret.jpg") == "other account");
    assert(library.import_file((outside + "/secret.jpg").c_str(), "旅行", created) == 0);
    assert(!strcmp(created, "旅行/secret (1).jpg"));
    assert(get(outside + "/secret.jpg") == "other account");

    scan(library);
    photo = find(library, "海边.JPG");
    assert(library.rename_item(library.item(photo), "10.png") == -EEXIST);
    assert(get(root + "/10.png") == "ten");
    assert(library.rename_item(library.item(photo), "../escape.jpg") == -EINVAL);
    assert(library.rename_item(library.item(photo), "renamed.txt") == -EINVAL);
    assert(library.rename_item(library.item(photo), "新海边.jpg") == 0);
    scan(library);
    photo = find(library, "新海边.jpg");
    assert(library.move_item(library.item(photo), "旅行/北京") == 0);
    assert(get(root + "/旅行/北京/新海边.jpg") == "original-photo");
    assert(!exists(root + "/新海边.jpg"));
    scan(library);
    photo = find(library, "新海边.jpg");
    assert(library.move_item(library.item(photo), "旅行/北京") == 0);
    assert(library.move_item(library.item(photo), "alias") == -ELOOP);
    assert(library.trash_item(library.item(photo)) == 0);
    assert(!exists(root + "/旅行/北京/新海边.jpg"));
    scan(library, true);
    assert(library.count() == 1 && !strcmp(library.item(0).name(), "新海边.jpg"));
    assert(!strcmp(library.item(0).original, "旅行/北京/新海边.jpg"));
    assert(rmdir((root + "/旅行/北京").c_str()) == 0);
    assert(library.restore_item(library.item(0), created) == 0);
    assert(get(root + "/旅行/北京/新海边.jpg") == "original-photo");
    scan(library);
    photo = find(library, "新海边.jpg");
    assert(library.trash_item(library.item(photo)) == 0);
    put(root + "/旅行/北京/新海边.jpg", "newer original");
    scan(library, true);
    assert(library.restore_item(library.item(0), created) == 0);
    assert(!strcmp(created, "旅行/北京/新海边 (1).jpg"));
    assert(get(root + "/旅行/北京/新海边.jpg") == "newer original");
    assert(get(root + "/旅行/北京/新海边 (1).jpg") == "original-photo");

    // A tampered restore record cannot escape the album or target internals.
    scan(library);
    photo = find(library, "新海边 (1).jpg");
    assert(library.trash_item(library.item(photo)) == 0);
    scan(library, true);
    std::string trash_path = root + "/" + library.item(0).path;
    std::string slot       = trash_path.substr(0, trash_path.find_last_of('/'));
    std::string metadata   = get(slot + "/origin");
    assert(metadata.size() == 1032);
    memset(&metadata[8], 0, metadata.size() - 8);
    memcpy(&metadata[8], "../../escape.jpg", 16);
    put(slot + "/origin", metadata);
    assert(library.restore_item(library.item(0), created) == -EINVAL);
    assert(exists(trash_path) && !exists(base + "/escape.jpg"));
    grants.allowed = ACCESS_READ | ACCESS_REMOVE;
    assert(library.remove_item(library.item(0)) == 0);
    assert(!exists(trash_path));

    // Every save failure preserves the source and existing destination names.
    grants.allowed = ACCESS_READ | ACCESS_WRITE | ACCESS_REMOVE;
    put(root + "/saved.png", "existing");
    const unsigned char data[] = {1, 2, 3, 4, 5, 6};
    fail_write                 = true;
    assert(library.save_copy(data, sizeof(data), "", "saved.png", created) == -ENOSPC);
    fail_write = false;
    assert(get(root + "/saved.png") == "existing" && !exists(root + "/saved (1).png"));
    fail_sync = true;
    assert(library.save_copy(data, sizeof(data), "", "saved.png", created) == -EIO);
    fail_sync   = false;
    fail_rename = true;
    assert(library.save_copy(data, sizeof(data), "", "saved.png", created) == -EIO);
    fail_rename = false;
    assert(get(root + "/saved.png") == "existing" && !exists(root + "/saved (1).png"));
    fail_write = fail_cleanup = true;
    assert(library.save_copy(data, sizeof(data), "", "saved.png", created) == -ENOSPC);
    fail_write = fail_cleanup = false;
    assert(library.recovery[0] && exists(library.recovery));
    assert(unlink(library.recovery) == 0);
    assert(library.save_copy(data, sizeof(data), "", "saved.png", created) == 0);
    assert(get(root + "/saved.png") == "existing");
    assert(get(root + "/saved (1).png") == std::string((const char *)data, sizeof(data)));

    // Directory renaming and deletion preserve nonempty albums.
    scan(library);
    int folder = find(library, "旅行");
    assert(folder >= 0 && library.remove_empty_album(library.item(folder)) == -ENOTEMPTY);
    assert(library.create_album("", "occupied") == 0);
    put(root + "/occupied/keep.png", "keep existing album");
    assert(library.rename_item(library.item(folder), "occupied") == -EEXIST);
    assert(get(root + "/occupied/keep.png") == "keep existing album");
    assert(exists(root + "/旅行/北京/新海边.jpg"));
    assert(library.rename_item(library.item(folder), "旅途") == 0);
    assert(exists(root + "/旅途/北京/新海边.jpg"));
    scan(library);
    photo       = find(library, "2.png");
    fail_rename = true;
    assert(library.trash_item(library.item(photo)) == -EIO);
    fail_rename = false;
    assert(get(root + "/2.png") == "two");
    scan(library, true);
    assert(library.count() == 0);

    // Independent processes can import the same name without clobbering.
    library.stop_scan();
    std::vector<pid_t> children;
    for (int i = 0; i < 2; ++i)
    {
        pid_t child = fork();
        assert(child >= 0);
        if (!child)
        {
            Library other;
            assert(other.initialize(root.c_str(), {&grants, album_permission, source_permission}));
            char destination[PATH_BYTES];
            assert(other.import_file((outside + "/secret.jpg").c_str(), "", destination) == 0);
            _exit(0);
        }
        children.push_back(child);
    }
    for (pid_t child : children)
    {
        int status;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    assert(get(root + "/secret.jpg") == "other account");
    assert(get(root + "/secret (1).jpg") == "other account");

    std::string guarded = base + "/guarded";
    assert(mkdir(guarded.c_str(), 0700) == 0);
    put(guarded + "/keep.png", "keep");
    assert(symlink(outside.c_str(), (guarded + "/.gallery").c_str()) == 0);
    Library isolated;
    assert(isolated.initialize(guarded.c_str(), {&grants, album_permission, source_permission}));
    scan(isolated);
    assert(isolated.trash_item(isolated.item(0)) == -ELOOP);
    assert(get(guarded + "/keep.png") == "keep" && !exists(outside + "/trash"));

    // Native mkdir can return success for an existing slot. Even a directory
    // appearing between lstat and mkdir must not overwrite an older record.
    std::string collisions = base + "/collisions";
    assert(mkdir(collisions.c_str(), 0700) == 0);
    put(collisions + "/new.png", "new photograph");
    Library collision_library;
    assert(collision_library.initialize(collisions.c_str(), {&grants, album_permission, source_permission}));
    scan(collision_library);
    collide_trash_slot = true;
    assert(collision_library.trash_item(collision_library.item(0)) == 0);
    assert(!collide_trash_slot && !exists(collisions + "/new.png"));
    assert(get(collided_slot + "/origin") == "older slot" && get(collided_slot + "/keep.png") == "older slot");
    scan(collision_library, true);
    int newest = find(collision_library, "new.png");
    assert(newest >= 0 && collision_library.restore_item(collision_library.item(newest), created) == 0);
    assert(get(collisions + "/new.png") == "new photograph");
    assert(get(collided_slot + "/keep.png") == "older slot");

    // A later refusal discards a previously populated index without another scan.
    directory_opens = 0;
    grants.allowed  = 0;
    assert(library.begin_scan(false) == -EACCES && !library.count() && !directory_opens);
    puts("Gallery library permission, I/O recovery, trash and concurrency checks passed");
}
