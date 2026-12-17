#include "./include/xapi_json.h"
#include "./include/xshortcut.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" int xj380_is_shortcut(const char *path)
{
    if (!path) return 0;
    const char *name = strrchr(path, '/');
    name             = name ? name + 1 : path;
    size_t length    = strlen(name);
    return length > 4 && !strcasecmp(name + length - 4, ".jlo");
}

extern "C" int xj380_shortcut_label(const char *name, char *out, uint64_t capacity)
{
    if (!name || !out || !capacity) return -EINVAL;
    size_t length = strlen(name);
    if (xj380_is_shortcut(name)) length -= 4;
    if (length >= capacity)
    {
        out[0] = '\0';
        return -ENAMETOOLONG;
    }
    memmove(out, name, length);
    out[length] = '\0';
    return 0;
}

static int shortcut_copy(char *out, size_t capacity, const char *value)
{
    size_t length = strlen(value);
    if (length >= capacity) return -ENAMETOOLONG;
    memcpy(out, value, length + 1);
    return 0;
}

// Normalize lexically so relative links do not depend on the launcher's cwd.
// Actual access and symlink traversal are still checked by the filesystem.
static int shortcut_absolute(const char *path, const char *base, char *out)
{
    if (!path || !path[0]) return -EINVAL;
    char   combined[XJ380_SHORTCUT_PATH_MAX];
    size_t prefix    = path[0] == '/' ? 0 : strlen(base);
    size_t length    = strlen(path);
    size_t separator = prefix && base[prefix - 1] != '/' ? 1 : 0;
    if (prefix + separator + length >= sizeof(combined)) return -ENAMETOOLONG;
    memcpy(combined, base, prefix);
    if (prefix && combined[prefix - 1] != '/') combined[prefix++] = '/';
    memcpy(combined + prefix, path, length + 1);

    size_t used        = 1;
    out[0]             = '/';
    const char *cursor = combined;
    while (*cursor)
    {
        while (*cursor == '/')
            ++cursor;
        const char *part = cursor;
        while (*cursor && *cursor != '/')
            ++cursor;
        size_t count = (size_t)(cursor - part);
        if (!count || (count == 1 && part[0] == '.')) continue;
        if (count == 2 && part[0] == '.' && part[1] == '.')
        {
            while (used > 1 && out[used - 1] != '/')
                --used;
            if (used > 1) --used;
            continue;
        }
        if (used > 1) out[used++] = '/';
        memcpy(out + used, part, count);
        used += count;
    }
    out[used] = '\0';
    return 0;
}

static int shortcut_source_path(const char *path, char *out)
{
    if (!path || !path[0]) return -EINVAL;
    char cwd[XJ380_SHORTCUT_PATH_MAX] = "/";
    if (path[0] != '/' && !getcwd(cwd, sizeof(cwd))) return -errno;
    return shortcut_absolute(path, cwd, out);
}

static char *shortcut_json_escape(char *out, const char *value)
{
    static const char hex[] = "0123456789abcdef";
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p)
    {
        if (*p == '"' || *p == '\\')
        {
            *out++ = '\\';
            *out++ = (char)*p;
        }
        else if (*p < 0x20)
        {
            memcpy(out, "\\u00", 4);
            out    += 4;
            *out++  = hex[*p >> 4];
            *out++  = hex[*p & 15];
        }
        else
            *out++ = (char)*p;
    }
    return out;
}

static int shortcut_write_fields(const char *destination, const XShortcutInfo &fields, unsigned mode)
{
    int    result = 0;
    // Each control byte can require six JSON bytes. Keep UTF-8 bytes intact.
    size_t capacity = (strlen(fields.path) + strlen(fields.icon)) * 6 + 32;
    char  *json     = (char *)malloc(capacity);
    if (!json) return -ENOMEM;
    char *end = json;
    memcpy(end, "{\"Path\":\"", 9);
    end += 9;
    end  = shortcut_json_escape(end, fields.path);
    memcpy(end, "\",\"Icon\":\"", 10);
    end += 10;
    end  = shortcut_json_escape(end, fields.icon);
    memcpy(end, "\"}\n", 3);
    end           += 3;
    size_t length  = (size_t)(end - json);
    int    fd      = open(destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0)
    {
        result = -errno;
        free(json);
        return result;
    }
    size_t written = 0;
    while (!result && written < length)
    {
        ssize_t count = write(fd, json + written, length - written);
        if (count < 0)
        {
            if (errno == EINTR) continue;
            result = -errno;
        }
        else if (!count)
            result = -EIO;
        else
            written += (size_t)count;
    }
    if (!result && fsync(fd) < 0) result = -errno;
    if (close(fd) < 0 && !result) result = -errno;
    if (result < 0) unlink(destination);
    free(json);
    return result;
}

extern "C" int xj380_create_shortcut(const char *path, const char *target, const char *icon)
{
    if (!xj380_is_shortcut(path) || !target || !target[0] || !icon) return -EINVAL;
    XShortcutInfo fields = {};
    char          destination[XJ380_SHORTCUT_PATH_MAX];
    int           result = shortcut_source_path(path, destination);
    if (!result) result = shortcut_source_path(target, fields.path);
    if (!result && icon[0]) result = shortcut_source_path(icon, fields.icon);
    if (result < 0) return result;
    struct stat info = {};
    if (stat(fields.path, &info) < 0) return -errno;
    if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) return -EINVAL;
    return shortcut_write_fields(destination, fields, 0644);
}

extern "C" int xj380_update_shortcut(const char *path, const char *target, const char *icon,
                                     const XShortcutInfo *expected)
{
    if (!xj380_is_shortcut(path) || !target || !target[0] || !icon) return -EINVAL;
    char destination[XJ380_SHORTCUT_PATH_MAX], directory[XJ380_SHORTCUT_PATH_MAX];
    int  result = shortcut_source_path(path, destination);
    if (result < 0) return result;
    struct stat original = {};
    if (lstat(destination, &original) < 0) return -errno;
    if (!S_ISREG(original.st_mode)) return -EINVAL;
    strcpy(directory, destination);
    char *slash                       = strrchr(directory, '/');
    slash[slash == directory ? 1 : 0] = '\0';
    XShortcutInfo fields              = {};
    result                            = shortcut_absolute(target, directory, fields.path);
    if (!result && icon[0]) result = shortcut_absolute(icon, directory, fields.icon);
    if (result < 0) return result;

    // Stage beside the link, so publication cannot cross filesystems. Never
    // truncate the live link, including when the disk fills or fsync fails.
    static unsigned sequence;
    char            temporary[XJ380_SHORTCUT_PATH_MAX];
    for (unsigned attempt = 0; attempt < 64; ++attempt)
    {
        unsigned serial = __atomic_add_fetch(&sequence, 1U, __ATOMIC_RELAXED);
        int      count =
            snprintf(temporary, sizeof(temporary), "%s/.jlo-edit-%ld-%u.tmp", directory, (long)getpid(), serial);
        if (count < 0 || (size_t)count >= sizeof(temporary)) return -ENAMETOOLONG;
        result = shortcut_write_fields(temporary, fields, original.st_mode & 0777);
        if (result != -EEXIST) break;
    }
    if (result < 0) return result;
    struct stat current = {};
    if (lstat(destination, &current) < 0)
        result = -errno;
    else if (!S_ISREG(current.st_mode) || current.st_dev != original.st_dev || current.st_ino != original.st_ino ||
             current.st_size != original.st_size || current.st_mtim.tv_sec != original.st_mtim.tv_sec ||
             current.st_mtim.tv_nsec != original.st_mtim.tv_nsec)
        result = -EAGAIN;
    if (!result && expected)
    {
        XShortcutInfo latest;
        if (xj380_read_shortcut(destination, &latest) < 0 || strcmp(latest.path, expected->path) ||
            strcmp(latest.icon, expected->icon))
            result = -EAGAIN;
    }
    if (!result && rename(temporary, destination) < 0) result = -errno;
    if (result < 0) unlink(temporary);
    return result;
}

extern "C" int xj380_read_shortcut(const char *path, XShortcutInfo *out)
{
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    char source[XJ380_SHORTCUT_PATH_MAX];
    int  result = shortcut_source_path(path, source);
    if (result < 0) return result;

    // Nonblocking open and fstat also reject devices/FIFOs masquerading as links.
    int fd = open(source, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -errno;
    struct stat info = {};
    result           = fstat(fd, &info) < 0 ? -errno : 0;
    if (!result && !S_ISREG(info.st_mode)) result = -EINVAL;
    if (!result && (info.st_size <= 0 || info.st_size > XJ380_SHORTCUT_FILE_MAX)) result = -EFBIG;
    char *text = result ? NULL : (char *)malloc((size_t)info.st_size + 2);
    if (!result && !text) result = -ENOMEM;
    size_t received = 0;
    while (!result && received <= (size_t)info.st_size)
    {
        ssize_t count = read(fd, text + received, (size_t)info.st_size + 1 - received);
        if (count < 0)
        {
            if (errno == EINTR) continue;
            result = -errno;
            break;
        }
        if (!count) break;
        received += (size_t)count;
    }
    close(fd);
    if (!result && received != (size_t)info.st_size) result = -EIO;
    if (result)
    {
        free(text);
        return result;
    }
    text[received] = '\0';
    if (memchr(text, '\0', received))
    {
        free(text);
        return -EINVAL;
    }

    XJsonDocument document = {};
    int           parsed   = xapi_parseJson(text, &document);
    free(text);
    if (parsed != XAPI_JSON_PARSE_OK) return parsed == XAPI_JSON_PARSE_NO_MEMORY ? -ENOMEM : -EINVAL;

    XJsonValue *target = xapi_jsonObjectGet(document.root, "Path");
    XJsonValue *icon   = xapi_jsonObjectGet(document.root, "Icon");
    if (!target || target->type != XAPI_JSON_VALUE_STRING || !target->as.stringValue[0]) result = -EINVAL;
    // Duplicate routing fields are ambiguous, even when one value is valid.
    unsigned paths = 0, icons = 0;
    if (document.root->type == XAPI_JSON_VALUE_OBJECT)
        for (XJsonObjectEntry *entry = document.root->as.objectValue; entry; entry = entry->next)
        {
            if (!strcmp(entry->key, "Path")) ++paths;
            if (!strcmp(entry->key, "Icon")) ++icons;
        }
    if (paths != 1 || icons > 1) result = -EINVAL;
    char *slash = strrchr(source, '/');
    if (slash == source)
        source[1] = '\0';
    else
        *slash = '\0';
    if (!result) result = shortcut_absolute(target->as.stringValue, source, out->path);
    if (!result && icon && icon->type == XAPI_JSON_VALUE_STRING && icon->as.stringValue[0])
    {
        if (shortcut_absolute(icon->as.stringValue, source, out->icon) < 0) out->icon[0] = '\0';
    }
    xapi_freeJsonDocument(&document);
    if (result) memset(out, 0, sizeof(*out));
    return result;
}

extern "C" int xj380_resolve_shortcut(const char *path, char *out, uint64_t capacity)
{
    if (!out || !capacity) return -EINVAL;
    char current[XJ380_SHORTCUT_PATH_MAX];
    int  result = shortcut_source_path(path, current);
    if (result < 0) return result;
    char     visited[XJ380_SHORTCUT_MAX_HOPS][XJ380_SHORTCUT_PATH_MAX];
    unsigned hops = 0;
    for (;;)
    {
        struct stat info = {};
        if (stat(current, &info) < 0) return -errno;
        if (S_ISDIR(info.st_mode) || !xj380_is_shortcut(current))
        {
            if (!S_ISDIR(info.st_mode) && !S_ISREG(info.st_mode)) return -EINVAL;
            return shortcut_copy(out, capacity, current);
        }
        if (hops == XJ380_SHORTCUT_MAX_HOPS) return -ELOOP;
        for (unsigned i = 0; i < hops; ++i)
            if (!strcmp(visited[i], current)) return -ELOOP;
        strcpy(visited[hops++], current);
        XShortcutInfo link;
        result = xj380_read_shortcut(current, &link);
        if (result < 0) return result;
        strcpy(current, link.path);
    }
}

extern "C" const char *xj380_shortcut_error(int error)
{
    switch (-error)
    {
    case ENOENT: return "shortcut.error.missing_target";
    case ENOTDIR: return "shortcut.error.missing_target";
    case EACCES: return "shortcut.error.access_denied";
    case EPERM: return "shortcut.error.access_denied";
    case ENAMETOOLONG: return "shortcut.error.path_too_long";
    case ELOOP: return "shortcut.error.loop";
    case EFBIG: return "shortcut.error.file_size";
    case ENOMEM: return "shortcut.error.no_memory";
    case EIO: return "shortcut.error.read_failed";
    default: return "shortcut.error.invalid";
    }
}
