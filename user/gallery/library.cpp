#include "library.h"
#include "../picturer/picturer_view.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace gallery {

static const char    *TRASH       = ".gallery/trash";
static const uint32_t TRASH_MAGIC = 0x31544758; // XGT1; fixed native little-endian record.

struct TrashRecord
{
    uint32_t magic, version;
    char     original[PATH_BYTES];
};

bool copy_text(char *out, size_t capacity, const char *text)
{
    return capacity <= 0x7fffffffU && picturer_copy_path(out, (int)capacity, text);
}

bool join_path(char *out, size_t capacity, const char *directory, const char *name)
{
    return capacity <= 0x7fffffffU && picturer_join_path(out, (int)capacity, directory, name);
}

const char *basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

const char *Item::name() const
{
    return basename(original ? original : path);
}

bool valid_name(const char *name)
{
    if (!name || !name[0] || name[0] == '.') return false;
    size_t length = strlen(name);
    if (length > 255 || name[length - 1] == ' ' || name[length - 1] == '.') return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
        if (*p < 32 || *p == 127 || strchr("/\\:*?\"<>|", *p)) return false;
    return true;
}

bool valid_relative(const char *path, bool allow_empty)
{
    if (!path || strlen(path) >= PATH_BYTES) return false;
    if (!path[0]) return allow_empty;
    const char *component = path;
    for (const char *p = path;; ++p)
    {
        if (*p && *p != '/') continue;
        size_t length = (size_t)(p - component);
        char   name[256];
        if (!length || length >= sizeof(name)) return false;
        memcpy(name, component, length);
        name[length] = '\0';
        if (!valid_name(name)) return false;
        if (!*p) return true;
        component = p + 1;
    }
}

bool matches_name(const char *filename, const char *query)
{
    if (!query || !query[0]) return true;
    for (const char *start = filename; *start; ++start)
    {
        const char *a = start, *b = query;
        while (*a && *b && picturer_lower((unsigned char)*a) == picturer_lower((unsigned char)*b))
        {
            ++a;
            ++b;
        }
        if (!*b) return true;
    }
    return false;
}

bool direct_child(const char *path, const char *directory)
{
    size_t n = strlen(directory);
    if (n && (strncmp(path, directory, n) || path[n] != '/')) return false;
    const char *tail = path + n + (n ? 1 : 0);
    return tail[0] && !strchr(tail, '/');
}

void parent_path(char *path)
{
    char *slash = strrchr(path, '/');
    if (slash)
        *slash = '\0';
    else
        path[0] = '\0';
}

bool format_date(int64_t timestamp, char *out, size_t capacity, const char *format)
{
    // Convert Unix days to a Gregorian date using bounded 400-year eras.
    // XAPI declares, but does not implement, hosted libc's strftime/localtime.
    if (timestamp < -2208988800LL || timestamp > 253402300799LL) return false;
    int64_t days = timestamp / 86400;
    if (timestamp < 0 && timestamp % 86400) --days;
    int64_t  march_days  = days + 719468;
    int64_t  era         = march_days / 146097;
    unsigned day_of_era  = (unsigned)(march_days - era * 146097);
    unsigned year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    unsigned day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    unsigned march_month = (5 * day_of_year + 2) / 153;
    unsigned day         = day_of_year - (153 * march_month + 2) / 5 + 1;
    unsigned month       = march_month < 10 ? march_month + 3 : march_month - 9;
    int      year        = (int)(era * 400 + year_of_era) + (month <= 2 ? 1 : 0);
    int      n           = snprintf(out, capacity, format, year, month, day);
    return n > 0 && (size_t)n < capacity;
}

static int system_error()
{
    return -(errno ? errno : EIO);
}

static bool write_all(int fd, const unsigned char *data, size_t size)
{
    while (size)
    {
        ssize_t n = write(fd, data, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0)
        {
            if (!n) errno = EIO;
            return false;
        }
        data += n;
        size -= (size_t)n;
    }
    return true;
}

Library::Library() : error(0), depth(0), items(NULL), item_count(0), capacity(0), sequence(0), trash_view(false)
{
    recovery[0] = root[0] = '\0';
    memset(&auth, 0, sizeof(auth));
}

Library::~Library()
{
    clear();
    free(items);
}

bool Library::initialize(const char *directory, Authorization authorization)
{
    clear();
    auth = authorization;
    return directory && directory[0] == '/' && copy_text(root, sizeof(root), directory);
}

int Library::require(unsigned access)
{
    recovery[0] = '\0';
    error       = auth.album ? auth.album(auth.context, access) : -EACCES;
    return error;
}

void Library::stop_scan()
{
    while (depth)
        closedir(frames[--depth].handle);
}

void Library::clear()
{
    stop_scan();
    for (unsigned i = 0; i < item_count; ++i)
    {
        free(items[i].path);
        free(items[i].original);
    }
    item_count = 0;
}

bool Library::absolute(const char *relative, char *out) const
{
    return !relative[0] ? copy_text(out, PATH_BYTES, root) : join_path(out, PATH_BYTES, root, relative);
}

static bool directory_marker(const char *relative, char *out)
{
    uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)relative; *p; ++p)
        hash = (hash ^ picturer_lower(*p)) * 1099511628211ULL;
    char parent[PATH_BYTES], name[80];
    if (!copy_text(parent, sizeof(parent), relative)) return false;
    parent_path(parent);
    snprintf(name, sizeof(name), ".gallery-reserve-%016llx.lock", (unsigned long long)hash);
    return join_path(out, PATH_BYTES, parent, name);
}

int Library::directory_busy(const char *relative) const
{
    char marker[PATH_BYTES], path[PATH_BYTES];
    if (!directory_marker(relative, marker) || !absolute(marker, path)) return -ENAMETOOLONG;
    struct stat st;
    if (lstat(path, &st) == 0) return -EBUSY;
    return errno == ENOENT ? 0 : system_error();
}

int Library::check_path(const char *relative, bool directory, bool internal) const
{
    if (!internal && !valid_relative(relative, true)) return -EINVAL;
    char path[PATH_BYTES];
    if (!copy_text(path, sizeof(path), root)) return -ENAMETOOLONG;
    struct stat st;
    if (lstat(path, &st) != 0) return system_error();
    if (!S_ISDIR(st.st_mode)) return -ENOTDIR;
    const char *start = relative;
    while (*start)
    {
        const char *end   = strchr(start, '/');
        size_t      count = end ? (size_t)(end - start) : strlen(start);
        size_t      used  = strlen(path);
        if (!count || used + count + 2 > sizeof(path)) return -ENAMETOOLONG;
        path[used++] = '/';
        memcpy(path + used, start, count);
        path[used + count] = '\0';
        if (lstat(path, &st) != 0) return system_error();
        if (S_ISLNK(st.st_mode)) return -ELOOP;
        if ((end || directory) ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) return -EINVAL;
        if (!internal && S_ISDIR(st.st_mode))
        {
            char   prefix[PATH_BYTES];
            size_t length = (size_t)(start - relative) + count;
            memcpy(prefix, relative, length);
            prefix[length] = '\0';
            int busy       = directory_busy(prefix);
            if (busy) return busy;
        }
        start += count + (end ? 1 : 0);
    }
    return 0;
}

int Library::push(const char *relative)
{
    if (depth == sizeof(frames) / sizeof(frames[0])) return -EOVERFLOW;
    int result = check_path(relative, true, true);
    if (result) return result;
    char path[PATH_BYTES];
    if (!absolute(relative, path)) return -ENAMETOOLONG;
    DIR *handle = opendir(path);
    if (!handle) return system_error();
    Frame &frame = frames[depth++];
    frame.handle = handle;
    copy_text(frame.relative, sizeof(frame.relative), relative);
    return 0;
}

int Library::begin_scan(bool deleted)
{
    clear();
    trash_view = deleted;
    if (require(ACCESS_READ)) return error;
    error = push(deleted ? TRASH : "");
    if (deleted && error == -ENOENT) error = 0;
    return error;
}

bool Library::append(const char *relative, const char *original, const struct stat &st)
{
    if (item_count == MAX_ITEMS)
    {
        error = -EOVERFLOW;
        return false;
    }
    if (item_count == capacity)
    {
        unsigned next        = capacity ? capacity * 2 : 128;
        Item    *replacement = (Item *)realloc(items, next * sizeof(Item));
        if (!replacement)
        {
            error = -ENOMEM;
            return false;
        }
        items    = replacement;
        capacity = next;
    }
    char *path   = strdup(relative);
    char *origin = original && original[0] ? strdup(original) : NULL;
    if (!path || (original && original[0] && !origin))
    {
        free(path);
        free(origin);
        error = -ENOMEM;
        return false;
    }
    items[item_count++] = {path, origin, (int64_t)st.st_mtime, (uint64_t)st.st_size, S_ISDIR(st.st_mode), false};
    return true;
}

bool Library::read_original(const char *slot, char *original) const
{
    original[0] = '\0';
    char relative[PATH_BYTES], path[PATH_BYTES];
    if (!join_path(relative, sizeof(relative), slot, "origin") || check_path(relative, false, true) ||
        !absolute(relative, path))
        return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    TrashRecord record = {};
    struct stat st;
    bool        ok       = fstat(fd, &st) == 0 && st.st_size == (long long)sizeof(record);
    size_t      received = 0;
    while (ok && received < sizeof(record))
    {
        ssize_t n = read(fd, (unsigned char *)&record + received, sizeof(record) - received);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0)
        {
            ok = false;
            break;
        }
        received += (size_t)n;
    }
    close(fd);
    return ok && record.magic == TRASH_MAGIC && record.version == 1 &&
           memchr(record.original, '\0', sizeof(record.original)) && valid_relative(record.original) &&
           copy_text(original, PATH_BYTES, record.original);
}

bool Library::scan_step(unsigned budget)
{
    bool changed = false;
    while (depth && budget--)
    {
        Frame &frame         = frames[depth - 1];
        errno                = 0;
        struct dirent *entry = readdir(frame.handle);
        if (!entry)
        {
            if (errno) error = system_error();
            closedir(frame.handle);
            --depth;
            continue;
        }
        if (!valid_name(entry->d_name)) continue;
        char relative[PATH_BYTES], path[PATH_BYTES];
        bool joined = frame.relative[0] ? join_path(relative, sizeof(relative), frame.relative, entry->d_name)
                                        : copy_text(relative, sizeof(relative), entry->d_name);
        if (!joined || !absolute(relative, path))
        {
            error = -ENAMETOOLONG;
            continue;
        }
        struct stat st;
        if (lstat(path, &st) != 0)
        {
            error = system_error();
            continue;
        }
        if (S_ISLNK(st.st_mode)) continue;
        if (S_ISDIR(st.st_mode))
        {
            if (!trash_view)
            {
                if (!append(relative, NULL, st))
                {
                    stop_scan();
                    return true;
                }
                changed = true;
            }
            // A trash slot has exactly one level, so untrusted nested folders
            // cannot turn the trash scan into a traversal of arbitrary data.
            if (!trash_view || depth == 1)
            {
                int result = push(relative);
                if (result) error = result;
            }
        }
        else if (S_ISREG(st.st_mode) && picturer_image_path(relative) && (!trash_view || depth == 2))
        {
            char original[PATH_BYTES] = {};
            if (trash_view) read_original(frame.relative, original);
            if (!append(relative, original, st))
            {
                stop_scan();
                return true;
            }
            changed = true;
        }
    }
    return changed;
}

int Library::ensure_directories(const char *relative, bool internal)
{
    if (!internal && !valid_relative(relative, true)) return -EINVAL;
    int result = check_path("", true);
    if (result) return result;
    char   part[PATH_BYTES] = {}, path[PATH_BYTES];
    size_t length           = strlen(relative);
    for (size_t i = 0; i <= length; ++i)
    {
        if (relative[i] && relative[i] != '/') continue;
        if (!i) continue;
        memcpy(part, relative, i);
        part[i] = '\0';
        if (!absolute(part, path)) return -ENAMETOOLONG;
        if (mkdir(path, 0700) != 0 && errno != EEXIST) return system_error();
        result = check_path(part, true, internal);
        if (result) return result;
    }
    return 0;
}

int Library::create_album(const char *parent, const char *name)
{
    if (require(ACCESS_READ | ACCESS_WRITE)) return error;
    if (!valid_name(name)) return -EINVAL;
    int result = check_path(parent, true);
    if (result) return result;
    char relative[PATH_BYTES], path[PATH_BYTES];
    if (!join_path(relative, sizeof(relative), parent, name) || !absolute(relative, path)) return -ENAMETOOLONG;
    result = directory_busy(relative);
    if (result) return result;
    struct stat existing;
    if (lstat(path, &existing) == 0) return -EEXIST;
    if (errno != ENOENT) return system_error();
    return mkdir(path, 0700) == 0 ? 0 : system_error();
}

void Library::cleanup(const char *relative, bool directory)
{
    char path[PATH_BYTES];
    if (!absolute(relative, path)) return;
    if ((directory ? rmdir(path) : unlink(path)) != 0 && errno != ENOENT && !recovery[0])
        copy_text(recovery, sizeof(recovery), path);
}

int Library::temporary(const char *album, char *relative)
{
    int result = check_path(album, true);
    if (result) return result;
    for (int attempt = 0; attempt < 128; ++attempt)
    {
        char name[80], path[PATH_BYTES];
        snprintf(name, sizeof(name), ".gallery-%u-%u.tmp", (unsigned)getpid(), ++sequence);
        if (!join_path(relative, PATH_BYTES, album, name) || !absolute(relative, path)) return -ENAMETOOLONG;
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd >= 0) return fd;
        if (errno != EEXIST) return system_error();
    }
    return -EEXIST;
}

int Library::reserve(const char *album, const char *name, bool numbered, bool directory, char *relative)
{
    if (!valid_name(name)) return -EINVAL;
    int result = check_path(album, true);
    if (result) return result;
    const char *extension = directory ? NULL : strrchr(name, '.');
    size_t      stem      = extension ? (size_t)(extension - name) : strlen(name);
    for (unsigned number = 0; number < (numbered ? 10000U : 1U); ++number)
    {
        char candidate[280], path[PATH_BYTES];
        if (!number)
            copy_text(candidate, sizeof(candidate), name);
        else
        {
            char suffix[24];
            snprintf(suffix, sizeof(suffix), " (%u)", number);
            size_t tail = strlen(suffix) + (extension ? strlen(extension) : 0);
            size_t take = stem < 255 - tail ? stem : 255 - tail;
            while (take && ((unsigned char)name[take] & 0xc0) == 0x80)
                --take;
            snprintf(candidate, sizeof(candidate), "%.*s%s%s", (int)take, name, suffix, extension ? extension : "");
        }
        if (!valid_name(candidate)) return -ENAMETOOLONG;
        if (!join_path(relative, PATH_BYTES, album, candidate) || !absolute(relative, path)) return -ENAMETOOLONG;
        if (directory)
        {
            // Native mkdir is idempotent for an existing directory. It is not
            // an exclusive reservation, unlike O_CREAT | O_EXCL for files.
            struct stat existing;
            if (lstat(path, &existing) == 0) return -EEXIST;
            if (errno != ENOENT) return system_error();
            if (mkdir(path, 0700) == 0) return 0;
        }
        else
        {
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
            if (fd >= 0)
            {
                if (close(fd) == 0) return 0;
                int failure = system_error();
                cleanup(relative);
                return failure;
            }
        }
        if (errno != EEXIST) return system_error();
    }
    return -EEXIST;
}

int Library::publish(const char *temporary_path, const char *album, const char *name, char *created)
{
    char destination[PATH_BYTES], from[PATH_BYTES], to[PATH_BYTES];
    int  result = reserve(album, name, true, false, destination);
    if (result)
    {
        cleanup(temporary_path);
        return result;
    }
    if (!absolute(temporary_path, from) || !absolute(destination, to))
    {
        cleanup(destination);
        cleanup(temporary_path);
        return -ENAMETOOLONG;
    }
    // XJ380 rename removes an existing destination. Only replace the empty
    // O_EXCL reservation we created, never a user's existing photograph.
    if (rename(from, to) != 0)
    {
        result = system_error();
        cleanup(destination);
        cleanup(temporary_path);
        return result;
    }
    copy_text(created, PATH_BYTES, destination);
    return 0;
}

int Library::import_file(const char *source, const char *album, char *created)
{
    created[0] = '\0';
    if (require(ACCESS_READ | ACCESS_WRITE | ACCESS_REMOVE)) return error;
    if (!source || strlen(source) >= PATH_BYTES || !picturer_image_path(source)) return -EINVAL;
    int result = auth.source ? auth.source(auth.context, source) : -EACCES;
    if (result) return result;
    int input = open(source, O_RDONLY | O_NOFOLLOW);
    if (input < 0) return system_error();
    struct stat st;
    if (fstat(input, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > MAX_FILE_BYTES)
    {
        close(input);
        return -EINVAL;
    }
    char partial[PATH_BYTES];
    int  output = temporary(album, partial);
    if (output < 0)
    {
        close(input);
        return output;
    }
    unsigned char buffer[16384];
    uint64_t      total = 0;
    for (;;)
    {
        ssize_t n = read(input, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0)
        {
            result = system_error();
            break;
        }
        if (!n) break;
        total += (uint64_t)n;
        if (total > MAX_FILE_BYTES)
        {
            result = -EFBIG;
            break;
        }
        if (!write_all(output, buffer, (size_t)n))
        {
            result = system_error();
            break;
        }
    }
    if (!result && total != (uint64_t)st.st_size) result = -EAGAIN;
    close(input);
    if (!result && fsync(output) != 0) result = system_error();
    if (close(output) != 0 && !result) result = system_error();
    if (result)
    {
        cleanup(partial);
        return result;
    }
    return publish(partial, album, basename(source), created);
}

int Library::save_copy(const unsigned char *data, size_t length, const char *album, const char *name, char *created)
{
    created[0] = '\0';
    if (require(ACCESS_READ | ACCESS_WRITE | ACCESS_REMOVE)) return error;
    if (!data || !length || length > MAX_FILE_BYTES || !valid_name(name) || !picturer_image_path(name)) return -EINVAL;
    char partial[PATH_BYTES];
    int  fd = temporary(album, partial);
    if (fd < 0) return fd;
    int result = write_all(fd, data, length) ? 0 : system_error();
    if (!result && fsync(fd) != 0) result = system_error();
    if (close(fd) != 0 && !result) result = system_error();
    if (result)
    {
        cleanup(partial);
        return result;
    }
    return publish(partial, album, name, created);
}

int Library::rename_item(const Item &source, const char *name)
{
    if (require(ACCESS_READ | ACCESS_WRITE | ACCESS_REMOVE)) return error;
    if (trash_view || !valid_name(name) || (!source.directory && !picturer_image_path(name))) return -EINVAL;
    int result = check_path(source.path, source.directory);
    if (result) return result;
    if (!strcmp(basename(source.path), name)) return 0;
    char parent[PATH_BYTES], destination[PATH_BYTES], from[PATH_BYTES], to[PATH_BYTES];
    copy_text(parent, sizeof(parent), source.path);
    parent_path(parent);
    char marker[PATH_BYTES] = {};
    if (source.directory)
    {
        char desired[PATH_BYTES], lock_path[PATH_BYTES];
        if (!join_path(desired, sizeof(desired), parent, name) || !directory_marker(desired, marker) ||
            !absolute(marker, lock_path))
            return -ENAMETOOLONG;
        // Cooperating instances reserve the destination using an exclusive
        // file, and keep it reserved until the directory rename completes.
        int fd = open(lock_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 0) return errno == EEXIST ? -EBUSY : system_error();
        if (close(fd) != 0)
        {
            result = system_error();
            cleanup(marker);
            return result;
        }
    }
    result = reserve(parent, name, false, source.directory, destination);
    if (result)
    {
        if (marker[0]) cleanup(marker);
        return result;
    }
    absolute(source.path, from);
    absolute(destination, to);
    result = rename(from, to) == 0 ? 0 : system_error();
    if (result) cleanup(destination, source.directory);
    if (marker[0]) cleanup(marker);
    return result;
}

int Library::move_item(const Item &source, const char *album)
{
    if (require(ACCESS_READ | ACCESS_WRITE | ACCESS_REMOVE)) return error;
    if (trash_view || source.directory) return -EINVAL;
    int result = check_path(source.path, false);
    if (result) return result;
    char current_album[PATH_BYTES];
    copy_text(current_album, sizeof(current_album), source.path);
    parent_path(current_album);
    if (!strcmp(current_album, album)) return 0;
    char destination[PATH_BYTES], from[PATH_BYTES], to[PATH_BYTES];
    result = reserve(album, basename(source.path), true, false, destination);
    if (result) return result;
    absolute(source.path, from);
    absolute(destination, to);
    if (rename(from, to) == 0) return 0;
    result = system_error();
    cleanup(destination);
    return result;
}

int Library::trash_item(const Item &source)
{
    if (require(ACCESS_READ | ACCESS_WRITE | ACCESS_REMOVE)) return error;
    if (trash_view || source.directory) return -EINVAL;
    int result = check_path(source.path, false);
    if (result) return result;
    result = ensure_directories(TRASH, true);
    if (result) return result;
    char            slot[PATH_BYTES], path[PATH_BYTES], metadata[PATH_BYTES];
    struct timespec now = {};
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t nonce = (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
    int      fd    = -1;
    for (int attempt = 0; attempt < 128; ++attempt)
    {
        snprintf(slot, sizeof(slot), "%s/%u-%llu-%u", TRASH, (unsigned)getpid(), (unsigned long long)nonce, ++sequence);
        if (!absolute(slot, path)) return -ENAMETOOLONG;
        struct stat existing;
        if (lstat(path, &existing) == 0) continue;
        if (errno != ENOENT) return system_error();
        if (mkdir(path, 0700) != 0)
        {
            if (errno == EEXIST) continue;
            return system_error();
        }
        if (!join_path(metadata, sizeof(metadata), slot, "origin") || !absolute(metadata, path))
        {
            cleanup(slot, true);
            return -ENAMETOOLONG;
        }
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd >= 0) break;
        // Never clean a slot whose exclusive record belongs to another attempt.
        if (errno == EEXIST) continue;
        result = system_error();
        cleanup(slot, true);
        return result;
    }
    if (fd < 0) return -EEXIST;
    TrashRecord record = {};
    record.magic       = TRASH_MAGIC;
    record.version     = 1;
    copy_text(record.original, sizeof(record.original), source.path);
    result = write_all(fd, (const unsigned char *)&record, sizeof(record)) ? 0 : system_error();
    if (!result && fsync(fd) != 0) result = system_error();
    if (close(fd) != 0 && !result) result = system_error();
    char destination[PATH_BYTES], from[PATH_BYTES];
    if (!join_path(destination, sizeof(destination), slot, basename(source.path)) || !absolute(destination, path))
        result = -ENAMETOOLONG;
    if (!result)
    {
        absolute(source.path, from);
        if (rename(from, path) != 0) result = system_error();
    }
    if (result)
    {
        cleanup(metadata);
        cleanup(slot, true);
    }
    return result;
}

void Library::clean_slot(const char *relative)
{
    char slot[PATH_BYTES], metadata[PATH_BYTES];
    copy_text(slot, sizeof(slot), relative);
    parent_path(slot);
    if (!strncmp(slot, ".gallery/trash/", strlen(".gallery/trash/")))
    {
        if (join_path(metadata, sizeof(metadata), slot, "origin")) cleanup(metadata);
        cleanup(slot, true);
    }
}

static bool valid_trash_path(const char *relative)
{
    const char *prefix = ".gallery/trash/";
    size_t      n      = strlen(prefix);
    if (strncmp(relative, prefix, n)) return false;
    const char *slash = strchr(relative + n, '/');
    if (!slash || strchr(slash + 1, '/')) return false;
    char   slot[256];
    size_t bytes = (size_t)(slash - relative - n);
    if (!bytes || bytes >= sizeof(slot)) return false;
    memcpy(slot, relative + n, bytes);
    slot[bytes] = '\0';
    return valid_name(slot) && valid_name(slash + 1) && picturer_image_path(slash + 1);
}

int Library::restore_item(const Item &source, char *created)
{
    created[0] = '\0';
    if (require(ACCESS_READ | ACCESS_WRITE | ACCESS_REMOVE)) return error;
    if (!trash_view || !valid_trash_path(source.path)) return -EINVAL;
    int result = check_path(source.path, false, true);
    if (result) return result;
    char slot[PATH_BYTES], original[PATH_BYTES], parent[PATH_BYTES];
    copy_text(slot, sizeof(slot), source.path);
    parent_path(slot);
    if (!read_original(slot, original)) return -EINVAL;
    copy_text(parent, sizeof(parent), original);
    parent_path(parent);
    result = ensure_directories(parent);
    if (result) return result;
    char destination[PATH_BYTES], from[PATH_BYTES], to[PATH_BYTES];
    result = reserve(parent, basename(original), true, false, destination);
    if (result) return result;
    absolute(source.path, from);
    absolute(destination, to);
    if (rename(from, to) != 0)
    {
        result = system_error();
        cleanup(destination);
        return result;
    }
    copy_text(created, PATH_BYTES, destination);
    clean_slot(source.path);
    return 0;
}

int Library::remove_item(const Item &source)
{
    if (require(ACCESS_READ | ACCESS_REMOVE)) return error;
    if (!trash_view || !valid_trash_path(source.path)) return -EINVAL;
    int result = check_path(source.path, false, true);
    if (result) return result;
    char path[PATH_BYTES];
    absolute(source.path, path);
    if (unlink(path) != 0) return system_error();
    clean_slot(source.path);
    return 0;
}

int Library::remove_empty_album(const Item &source)
{
    if (require(ACCESS_READ | ACCESS_REMOVE)) return error;
    if (trash_view || !source.directory) return -EINVAL;
    int result = check_path(source.path, true);
    if (result) return result;
    char path[PATH_BYTES];
    absolute(source.path, path);
    return rmdir(path) == 0 ? 0 : system_error();
}

} // namespace gallery
