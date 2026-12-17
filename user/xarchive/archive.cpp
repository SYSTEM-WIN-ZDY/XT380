#include "archive.h"
#include "deflate.h"
#include <xi18n.h>

static int xa_language = 0;

void xa_set_language(int language)
{
    xa_language = language;
}

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint64_t XA_OFFSET_MAX = 0x7fffffffffffffffULL;
static const uint32_t XA_MAX_ENTRIES_INTERNAL = XA_MAX_ENTRIES;
static const size_t XA_ZIP_EOCD_SEARCH = 65557;

struct XaZipEntry
{
    char name[XA_PATH_MAX];
    uint32_t name_size;
    uint32_t crc;
    uint64_t compressed_size;
    uint64_t size;
    uint64_t local_offset;
    uint64_t data_limit;
    uint32_t external_attributes;
    uint16_t method;
    uint16_t flags;
    uint8_t is_dir;
    uint8_t zip64_sizes;
};

struct XaCreateContext
{
    int fd;
    int format;
    char output[XA_PATH_MAX];
    XaZipEntry *zip_entries;
    uint32_t zip_count;
    uint32_t entry_count;
    uint64_t output_inode;
    uint64_t output_device;
    uint64_t bytes_written;
    char *error;
    size_t error_size;
};

static void set_error(char *error, size_t error_size, const char *message)
{
    if (error == NULL || error_size == 0) return;
    strncpy(error, message, error_size - 1);
    error[error_size - 1] = '\0';
}

static bool write_all(int fd, const void *data, size_t size)
{
    const uint8_t *bytes = (const uint8_t *)data;
    while (size != 0)
    {
        ssize_t written = write(fd, bytes, size);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        bytes += written;
        size -= (size_t)written;
    }
    return true;
}

static bool read_all(int fd, void *data, size_t size)
{
    uint8_t *bytes = (uint8_t *)data;
    while (size != 0)
    {
        ssize_t got = read(fd, bytes, size);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        bytes += got;
        size -= (size_t)got;
    }
    return true;
}

static bool read_at(int fd, uint64_t offset, void *data, size_t size)
{
    if (offset > 0x7fffffffffffffffULL || lseek(fd, (off_t)offset, SEEK_SET) < 0) return false;
    return read_all(fd, data, size);
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_u16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put_u32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static uint64_t get_u64(const uint8_t *p)
{
    return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32);
}

static void put_u64(uint8_t *p, uint64_t value)
{
    put_u32(p, (uint32_t)value);
    put_u32(p + 4, (uint32_t)(value >> 32));
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t size)
{
    // Table-driven CRC keeps verification linear and practical for multi-GiB
    // streams. The running value can be resumed at any I/O buffer boundary.
    static const uint32_t table[256] = {
    0x00000000U, 0x77073096U, 0xee0e612cU, 0x990951baU, 0x076dc419U, 0x706af48fU, 0xe963a535U, 0x9e6495a3U,
    0x0edb8832U, 0x79dcb8a4U, 0xe0d5e91eU, 0x97d2d988U, 0x09b64c2bU, 0x7eb17cbdU, 0xe7b82d07U, 0x90bf1d91U,
    0x1db71064U, 0x6ab020f2U, 0xf3b97148U, 0x84be41deU, 0x1adad47dU, 0x6ddde4ebU, 0xf4d4b551U, 0x83d385c7U,
    0x136c9856U, 0x646ba8c0U, 0xfd62f97aU, 0x8a65c9ecU, 0x14015c4fU, 0x63066cd9U, 0xfa0f3d63U, 0x8d080df5U,
    0x3b6e20c8U, 0x4c69105eU, 0xd56041e4U, 0xa2677172U, 0x3c03e4d1U, 0x4b04d447U, 0xd20d85fdU, 0xa50ab56bU,
    0x35b5a8faU, 0x42b2986cU, 0xdbbbc9d6U, 0xacbcf940U, 0x32d86ce3U, 0x45df5c75U, 0xdcd60dcfU, 0xabd13d59U,
    0x26d930acU, 0x51de003aU, 0xc8d75180U, 0xbfd06116U, 0x21b4f4b5U, 0x56b3c423U, 0xcfba9599U, 0xb8bda50fU,
    0x2802b89eU, 0x5f058808U, 0xc60cd9b2U, 0xb10be924U, 0x2f6f7c87U, 0x58684c11U, 0xc1611dabU, 0xb6662d3dU,
    0x76dc4190U, 0x01db7106U, 0x98d220bcU, 0xefd5102aU, 0x71b18589U, 0x06b6b51fU, 0x9fbfe4a5U, 0xe8b8d433U,
    0x7807c9a2U, 0x0f00f934U, 0x9609a88eU, 0xe10e9818U, 0x7f6a0dbbU, 0x086d3d2dU, 0x91646c97U, 0xe6635c01U,
    0x6b6b51f4U, 0x1c6c6162U, 0x856530d8U, 0xf262004eU, 0x6c0695edU, 0x1b01a57bU, 0x8208f4c1U, 0xf50fc457U,
    0x65b0d9c6U, 0x12b7e950U, 0x8bbeb8eaU, 0xfcb9887cU, 0x62dd1ddfU, 0x15da2d49U, 0x8cd37cf3U, 0xfbd44c65U,
    0x4db26158U, 0x3ab551ceU, 0xa3bc0074U, 0xd4bb30e2U, 0x4adfa541U, 0x3dd895d7U, 0xa4d1c46dU, 0xd3d6f4fbU,
    0x4369e96aU, 0x346ed9fcU, 0xad678846U, 0xda60b8d0U, 0x44042d73U, 0x33031de5U, 0xaa0a4c5fU, 0xdd0d7cc9U,
    0x5005713cU, 0x270241aaU, 0xbe0b1010U, 0xc90c2086U, 0x5768b525U, 0x206f85b3U, 0xb966d409U, 0xce61e49fU,
    0x5edef90eU, 0x29d9c998U, 0xb0d09822U, 0xc7d7a8b4U, 0x59b33d17U, 0x2eb40d81U, 0xb7bd5c3bU, 0xc0ba6cadU,
    0xedb88320U, 0x9abfb3b6U, 0x03b6e20cU, 0x74b1d29aU, 0xead54739U, 0x9dd277afU, 0x04db2615U, 0x73dc1683U,
    0xe3630b12U, 0x94643b84U, 0x0d6d6a3eU, 0x7a6a5aa8U, 0xe40ecf0bU, 0x9309ff9dU, 0x0a00ae27U, 0x7d079eb1U,
    0xf00f9344U, 0x8708a3d2U, 0x1e01f268U, 0x6906c2feU, 0xf762575dU, 0x806567cbU, 0x196c3671U, 0x6e6b06e7U,
    0xfed41b76U, 0x89d32be0U, 0x10da7a5aU, 0x67dd4accU, 0xf9b9df6fU, 0x8ebeeff9U, 0x17b7be43U, 0x60b08ed5U,
    0xd6d6a3e8U, 0xa1d1937eU, 0x38d8c2c4U, 0x4fdff252U, 0xd1bb67f1U, 0xa6bc5767U, 0x3fb506ddU, 0x48b2364bU,
    0xd80d2bdaU, 0xaf0a1b4cU, 0x36034af6U, 0x41047a60U, 0xdf60efc3U, 0xa867df55U, 0x316e8eefU, 0x4669be79U,
    0xcb61b38cU, 0xbc66831aU, 0x256fd2a0U, 0x5268e236U, 0xcc0c7795U, 0xbb0b4703U, 0x220216b9U, 0x5505262fU,
    0xc5ba3bbeU, 0xb2bd0b28U, 0x2bb45a92U, 0x5cb36a04U, 0xc2d7ffa7U, 0xb5d0cf31U, 0x2cd99e8bU, 0x5bdeae1dU,
    0x9b64c2b0U, 0xec63f226U, 0x756aa39cU, 0x026d930aU, 0x9c0906a9U, 0xeb0e363fU, 0x72076785U, 0x05005713U,
    0x95bf4a82U, 0xe2b87a14U, 0x7bb12baeU, 0x0cb61b38U, 0x92d28e9bU, 0xe5d5be0dU, 0x7cdcefb7U, 0x0bdbdf21U,
    0x86d3d2d4U, 0xf1d4e242U, 0x68ddb3f8U, 0x1fda836eU, 0x81be16cdU, 0xf6b9265bU, 0x6fb077e1U, 0x18b74777U,
    0x88085ae6U, 0xff0f6a70U, 0x66063bcaU, 0x11010b5cU, 0x8f659effU, 0xf862ae69U, 0x616bffd3U, 0x166ccf45U,
    0xa00ae278U, 0xd70dd2eeU, 0x4e048354U, 0x3903b3c2U, 0xa7672661U, 0xd06016f7U, 0x4969474dU, 0x3e6e77dbU,
    0xaed16a4aU, 0xd9d65adcU, 0x40df0b66U, 0x37d83bf0U, 0xa9bcae53U, 0xdebb9ec5U, 0x47b2cf7fU, 0x30b5ffe9U,
    0xbdbdf21cU, 0xcabac28aU, 0x53b39330U, 0x24b4a3a6U, 0xbad03605U, 0xcdd70693U, 0x54de5729U, 0x23d967bfU,
    0xb3667a2eU, 0xc4614ab8U, 0x5d681b02U, 0x2a6f2b94U, 0xb40bbe37U, 0xc30c8ea1U, 0x5a05df1bU, 0x2d02ef8dU,
    };
    crc = ~crc;
    for (size_t i = 0; i < size; ++i) crc = table[(crc ^ data[i]) & 255U] ^ (crc >> 8);
    return ~crc;
}

// File I/O adapters bound every transfer to the declared entry length. A short
// read is an error, whereas exhausting that length is normal stream EOF.
struct XaFileStream
{
    int fd;
    uint64_t remaining, total;
    uint32_t crc;
    bool update_crc;
};

static ssize_t stream_read(void *context, void *data, size_t capacity)
{
    XaFileStream *stream = (XaFileStream *)context;
    if (!stream->remaining) return 0;
    if (stream->remaining < capacity) capacity = (size_t)stream->remaining;
    ssize_t got;
    do { got = read(stream->fd, data, capacity); } while (got < 0 && errno == EINTR);
    if (got <= 0 || (uint64_t)got > capacity) return -1;
    stream->remaining -= (uint64_t)got;
    stream->total += (uint64_t)got;
    if (stream->update_crc) stream->crc = crc32_update(stream->crc, (const uint8_t *)data, (size_t)got);
    return got;
}

static int stream_write(void *context, const void *data, size_t size)
{
    XaFileStream *stream = (XaFileStream *)context;
    if (size > stream->remaining || (stream->fd >= 0 && !write_all(stream->fd, data, size))) return -1;
    stream->remaining -= size;
    stream->total += size;
    if (stream->update_crc) stream->crc = crc32_update(stream->crc, (const uint8_t *)data, size);
    return 0;
}

static bool context_write(XaCreateContext *context, const void *data, size_t size)
{
    if (context->bytes_written > XA_OFFSET_MAX || size > XA_OFFSET_MAX - context->bytes_written ||
        !write_all(context->fd, data, size)) return false;
    context->bytes_written += size;
    return true;
}

static bool is_zip_path(const char *path)
{
    size_t length = strlen(path);
    return length >= 4 && strcasecmp(path + length - 4, ".zip") == 0;
}

static bool is_tar_path(const char *path)
{
    size_t length = strlen(path);
    return length >= 4 && strcasecmp(path + length - 4, ".tar") == 0;
}

static bool copy_text(char *out, size_t capacity, const char *text)
{
    if (out == NULL || capacity == 0 || text == NULL) return false;
    size_t length = strlen(text);
    if (length >= capacity) return false;
    memcpy(out, text, length + 1);
    return true;
}

static const char *base_name(const char *path)
{
    const char *name = strrchr(path, '/');
    return name == NULL ? path : name + 1;
}

static bool join_path(char *out, size_t capacity, const char *left, const char *right)
{
    size_t left_size = strlen(left);
    bool slash = left_size != 0 && left[left_size - 1] != '/';
    int length = snprintf(out, capacity, "%s%s%s", left, slash ? "/" : "", right);
    return length >= 0 && (size_t)length < capacity;
}

// Normalize relative paths before comparing sources with an output inside the
// selected tree. This also lets callers archive "dir/" and the current folder.
static bool absolute_path(char *out, size_t capacity, const char *path)
{
    if (path == NULL || path[0] == '\0') return false;
    char source[XA_PATH_MAX];
    if (path[0] == '/')
    {
        if (!copy_text(source, sizeof(source), path)) return false;
    }
    else
    {
        char cwd[XA_PATH_MAX];
        if (getcwd(cwd, sizeof(cwd)) == NULL || !join_path(source, sizeof(source), cwd, path)) return false;
    }
    size_t used = 1;
    if (capacity < 2) return false;
    out[0] = '/';
    const char *part = source;
    while (*part)
    {
        while (*part == '/') ++part;
        const char *end = part;
        while (*end && *end != '/') ++end;
        size_t length = (size_t)(end - part);
        if (length == 2 && part[0] == '.' && part[1] == '.')
        {
            while (used > 1 && out[used - 1] != '/') --used;
            if (used > 1) --used;
        }
        else if (length && !(length == 1 && part[0] == '.'))
        {
            if (used + (used > 1) + length >= capacity) return false;
            if (used > 1) out[used++] = '/';
            memcpy(out + used, part, length);
            used += length;
        }
        part = end;
    }
    out[used] = '\0';
    return true;
}

static bool join_archive_name(char *out, size_t capacity, const char *parent, const char *name, bool directory)
{
    int length = snprintf(out, capacity, "%s%s%s%s", parent, parent[0] ? "/" : "", name,
                          directory ? "/" : "");
    return length >= 0 && (size_t)length < capacity;
}

static bool is_safe_archive_name(const char *name)
{
    if (name == NULL || name[0] == '\0' || name[0] == '/' || name[0] == '\\') return false;
    if (((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z')) && name[1] == ':') return false;
    const char *component = name;
    for (const char *p = name;; ++p)
    {
        // FAT and Windows interpret ':' and '\\' specially. Reject both even
        // when reading on a POSIX host so extraction has identical semantics.
        if (*p == '\\' || *p == ':' || (*p && (uint8_t)*p < 32)) return false;
        if (*p == '/' || *p == '\0')
        {
            size_t length = (size_t)(p - component);
            if (length == 2 && component[0] == '.' && component[1] == '.') return false;
            // FAT drops trailing spaces/dots. Reject aliases such as ".. "
            // before they reach that filesystem's path normalizer.
            if (length && (component[length - 1] == ' ' || component[length - 1] == '.') &&
                !(length == 1 && component[0] == '.')) return false;
            if (*p == '\0') break;
            component = p + 1;
        }
    }
    return true;
}

static bool valid_utf8(const char *text)
{
    const uint8_t *p = (const uint8_t *)text;
    while (*p)
    {
        uint32_t code = *p++;
        if (code < 128) continue;
        unsigned count;
        uint32_t minimum;
        if (code >= 0xc2 && code <= 0xdf) { code &= 31; count = 1; minimum = 0x80; }
        else if (code >= 0xe0 && code <= 0xef) { code &= 15; count = 2; minimum = 0x800; }
        else if (code >= 0xf0 && code <= 0xf4) { code &= 7; count = 3; minimum = 0x10000; }
        else return false;
        while (count--)
        {
            if ((*p & 0xc0) != 0x80) return false;
            code = (code << 6) | (*p++ & 63);
        }
        if (code < minimum || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff)) return false;
    }
    return true;
}

static bool zip_entry_name(const XaZipEntry *entry, char out[XA_PATH_MAX])
{
    if (valid_utf8(entry->name)) return copy_text(out, XA_PATH_MAX, entry->name);
    if (entry->flags & 0x0800) return false;
    // Classic ZIP names without the UTF-8 bit use IBM code page 437. Keep the
    // original bytes in XaZipEntry for local/central-header comparisons.
    static const uint16_t cp437[128] = {
        0x00c7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7,
        0x00ea, 0x00eb, 0x00e8, 0x00ef, 0x00ee, 0x00ec, 0x00c4, 0x00c5,
        0x00c9, 0x00e6, 0x00c6, 0x00f4, 0x00f6, 0x00f2, 0x00fb, 0x00f9,
        0x00ff, 0x00d6, 0x00dc, 0x00a2, 0x00a3, 0x00a5, 0x20a7, 0x0192,
        0x00e1, 0x00ed, 0x00f3, 0x00fa, 0x00f1, 0x00d1, 0x00aa, 0x00ba,
        0x00bf, 0x2310, 0x00ac, 0x00bd, 0x00bc, 0x00a1, 0x00ab, 0x00bb,
        0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
        0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510,
        0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f,
        0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567,
        0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256b,
        0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580,
        0x03b1, 0x00df, 0x0393, 0x03c0, 0x03a3, 0x03c3, 0x00b5, 0x03c4,
        0x03a6, 0x0398, 0x03a9, 0x03b4, 0x221e, 0x03c6, 0x03b5, 0x2229,
        0x2261, 0x00b1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00f7, 0x2248,
        0x00b0, 0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2, 0x25a0, 0x00a0};
    size_t used = 0;
    for (const uint8_t *p = (const uint8_t *)entry->name; *p; ++p)
    {
        uint32_t code = *p < 128 ? *p : cp437[*p - 128];
        size_t length = code < 128 ? 1 : code < 2048 ? 2 : 3;
        if (used + length >= XA_PATH_MAX) return false;
        if (length == 3) out[used++] = (char)(0xe0 | (code >> 12));
        if (length >= 2) out[used++] = (char)((length == 2 ? 0xc0 : 0x80) | ((code >> 6) & (length == 2 ? 31 : 63)));
        out[used++] = (char)(length == 1 ? code : (0x80 | (code & 63)));
    }
    out[used] = '\0';
    return true;
}

static bool ensure_directory(const char *path)
{
    if (path == NULL || path[0] == '\0') return false;
    char current[XA_PATH_MAX];
    if (!copy_text(current, sizeof(current), path)) return false;
    size_t length = strlen(current);
    while (length > 1 && current[length - 1] == '/') current[--length] = '\0';

    for (size_t i = 1; i <= length; ++i)
    {
        if (current[i] != '/' && current[i] != '\0') continue;
        char saved = current[i];
        current[i] = '\0';
        if (current[0] != '\0' && strcmp(current, ".") != 0)
        {
            struct stat info;
            if (lstat(current, &info) != 0)
            {
                if (mkdir(current, 0755) != 0 && errno != EEXIST)
                {
                    current[i] = saved;
                    return false;
                }
                if (lstat(current, &info) != 0)
                {
                    current[i] = saved;
                    return false;
                }
            }
            if (!S_ISDIR(info.st_mode) || S_ISLNK(info.st_mode))
            {
                current[i] = saved;
                return false;
            }
        }
        current[i] = saved;
    }
    return true;
}

static bool ensure_parent_directory(const char *path)
{
    char parent[XA_PATH_MAX];
    if (!copy_text(parent, sizeof(parent), path)) return false;
    char *slash = strrchr(parent, '/');
    if (slash == NULL) return true;
    if (slash == parent) slash[1] = '\0';
    else *slash = '\0';
    return ensure_directory(parent);
}

static bool make_output_path(char *out, size_t capacity, const char *destination, const char *entry_name)
{
    if (!is_safe_archive_name(entry_name)) return false;
    if (!join_path(out, capacity, destination, entry_name)) return false;
    return true;
}

static bool parse_octal(const uint8_t *field, size_t length, uint64_t *value)
{
    if (length && (field[0] & 0x80))
    {
        // GNU/POSIX base-256 extension; negative sizes are invalid.
        if (field[0] & 0x40) return false;
        uint64_t result = field[0] & 0x3f;
        for (size_t i = 1; i < length; ++i)
        {
            if (result > (~0ULL >> 8)) return false;
            result = (result << 8) | field[i];
        }
        *value = result;
        return true;
    }
    uint64_t result = 0;
    size_t i = 0;
    while (i < length && (field[i] == ' ' || field[i] == '\0')) ++i;
    if (i == length) { *value = 0; return true; }
    bool has_digit = false;
    for (; i < length && field[i] != '\0' && field[i] != ' '; ++i)
    {
        uint64_t digit = field[i] - '0';
        if (field[i] < '0' || field[i] > '7' || result > ((~(uint64_t)0 - digit) >> 3)) return false;
        result = (result << 3) | digit;
        has_digit = true;
    }
    *value = result;
    return has_digit;
}

static void put_octal(uint8_t *field, size_t length, uint64_t value)
{
    memset(field, '0', length);
    if (length == 0) return;
    field[length - 1] = '\0';
    for (size_t i = length - 1; i > 0 && value != 0;)
    {
        --i;
        field[i] = (uint8_t)('0' + (value & 7U));
        value >>= 3;
    }
}

static bool tar_header_name(uint8_t header[512], const char *name)
{
    size_t length = strlen(name);
    if (length <= 100)
    {
        memcpy(header, name, length);
        return true;
    }
    for (const char *slash = name + length; slash > name; --slash)
    {
        if (slash[-1] != '/') continue;
        size_t prefix_length = (size_t)(slash - name - 1);
        size_t suffix_length = length - (size_t)(slash - name);
        if (prefix_length <= 155 && suffix_length <= 100 && suffix_length != 0)
        {
            memcpy(header, slash, suffix_length);
            memcpy(header + 345, name, prefix_length);
            return true;
        }
    }
    return false;
}

static bool write_tar_header(XaCreateContext *context, const char *name, uint64_t size, bool directory)
{
    uint8_t header[512] = {};
    if (!tar_header_name(header, name))
    {
        // A PAX path record preserves long UTF-8 components without truncating
        // them to ustar's 100-byte name / 155-byte prefix fields.
        char record[XA_PATH_MAX + 32];
        size_t length = strlen(name) + 8;
        for (;;)
        {
            int written = snprintf(record, sizeof(record), "%llu path=%s\n", (unsigned long long)length, name);
            if (written < 0 || (size_t)written >= sizeof(record)) return false;
            if ((size_t)written == length) break;
            length = (size_t)written;
        }
        uint8_t pax[512] = {};
        memcpy(pax, "PaxHeaders/XArchive", 18);
        put_octal(pax + 100, 8, 0644);
        put_octal(pax + 124, 12, length);
        pax[156] = 'x';
        memcpy(pax + 257, "ustar\00000", 8);
        memset(pax + 148, ' ', 8);
        unsigned checksum = 0;
        for (size_t i = 0; i < sizeof(pax); ++i) checksum += pax[i];
        snprintf((char *)pax + 148, 7, "%06o", checksum);
        pax[155] = ' ';
        uint8_t zeros[512] = {};
        size_t padding = (512 - (length & 511)) & 511;
        if (!write_all(context->fd, pax, sizeof(pax)) || !write_all(context->fd, record, length) ||
            !write_all(context->fd, zeros, padding)) return false;
        context->bytes_written += 512 + length + padding;
        memset(header, 0, sizeof(header));
        memcpy(header, "entry", 5); // Replaced by the preceding PAX path.
    }
    put_octal(header + 100, 8, directory ? 0755 : 0644);
    put_octal(header + 108, 8, 0);
    put_octal(header + 116, 8, 0);
    put_octal(header + 124, 12, directory ? 0 : size);
    put_octal(header + 136, 12, 0);
    memset(header + 148, ' ', 8);
    header[156] = directory ? '5' : '0';
    memcpy(header + 257, "ustar", 5);
    header[262] = '\0';
    header[263] = '0';
    header[264] = '0';
    unsigned checksum = 0;
    for (size_t i = 0; i < sizeof(header); ++i) checksum += header[i];
    snprintf((char *)header + 148, 7, "%06o", checksum);
    header[154] = '\0';
    header[155] = ' ';
    if (!write_all(context->fd, header, sizeof(header))) return false;
    context->bytes_written += sizeof(header);
    return true;
}

static bool zip_push_entry(XaCreateContext *context, const XaZipEntry *entry)
{
    if (context->zip_count >= XA_MAX_ENTRIES_INTERNAL)
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.zip_too_many_entries", "ZIP 文件条目过多（最多 2048 项）"));
        return false;
    }
    context->zip_entries[context->zip_count++] = *entry;
    return true;
}

static bool zip_write_entry(XaCreateContext *context, const char *name, const char *source_path,
                            uint64_t size, bool directory)
{
    XaZipEntry entry = {};
    if (!copy_text(entry.name, sizeof(entry.name), name) || !name[0] || size > XA_OFFSET_MAX)
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.zip_path_or_size_invalid", "ZIP 路径或文件大小无效"));
        return false;
    }
    entry.name_size = (uint32_t)strlen(name);
    entry.size = size;
    entry.local_offset = context->bytes_written;
    entry.method = directory ? 0 : 8;
    entry.flags = directory ? 0x0800 : 0x0808;
    entry.is_dir = directory;
    entry.external_attributes = directory ? ((uint32_t)0040755 << 16) | 0x10U : ((uint32_t)0100644 << 16);
    // Reserve ZIP64 before emitting an unknown compressed length. Stored
    // Deflate blocks bound worst-case growth to five bytes per 65535 bytes.
    uint64_t worst = size + (size / 65535 + 1) * 5 + 2;
    entry.zip64_sizes = size >= 0xffffffffULL || worst >= 0xffffffffULL;
    uint8_t header[30] = {}, extra[20] = {};
    put_u32(header, 0x04034b50U);
    put_u16(header + 4, entry.zip64_sizes ? 45 : 20);
    put_u16(header + 6, entry.flags);
    put_u16(header + 8, entry.method);
    put_u16(header + 12, 0x21);
    put_u16(header + 26, (uint16_t)entry.name_size);
    if (entry.zip64_sizes)
    {
        put_u32(header + 18, 0xffffffffU);
        put_u32(header + 22, 0xffffffffU);
        put_u16(header + 28, sizeof(extra));
        put_u16(extra, 1);
        put_u16(extra + 2, 16);
        // Bit 3 signals that final sizes and CRC follow the data. Zero-valued
        // ZIP64 extra sizes are placeholders until that descriptor is written.
    }
    if (!context_write(context, header, sizeof(header)) ||
        !context_write(context, name, entry.name_size) ||
        (entry.zip64_sizes && !context_write(context, extra, sizeof(extra)))) return false;
    if (!directory)
    {
        int source = open(source_path, O_RDONLY);
        if (source < 0)
        {
            set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.zip_input_open_failed", "无法打开 ZIP 输入文件"));
            return false;
        }
        XaFileStream input = {source, size, 0, 0, true};
        XaFileStream output = {context->fd, XA_OFFSET_MAX - context->bytes_written, 0, 0, false};
        uint64_t input_size = 0, output_size = 0;
        bool ok = xa_deflate_compress_stream(stream_read, &input, stream_write, &output,
                                             &input_size, &output_size) == 0 && input_size == size;
        if (close(source) != 0) ok = false;
        if (!ok)
        {
            set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.zip_compress_or_io_failed", "ZIP 流式压缩或文件读写失败"));
            return false;
        }
        entry.crc = input.crc;
        entry.compressed_size = output_size;
        context->bytes_written += output_size;
        if (!entry.zip64_sizes && output_size >= 0xffffffffULL) return false;
        uint8_t descriptor[24] = {};
        put_u32(descriptor, 0x08074b50U);
        put_u32(descriptor + 4, entry.crc);
        if (entry.zip64_sizes)
        {
            put_u64(descriptor + 8, entry.compressed_size);
            put_u64(descriptor + 16, entry.size);
        }
        else
        {
            put_u32(descriptor + 8, (uint32_t)entry.compressed_size);
            put_u32(descriptor + 12, (uint32_t)entry.size);
        }
        if (!context_write(context, descriptor, entry.zip64_sizes ? 24 : 16)) return false;
    }
    return zip_push_entry(context, &entry);
}

static bool create_entry(XaCreateContext *context, const char *source_path, const char *archive_parent, unsigned depth)
{
    if (depth > 32)
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.directory_depth_exceeded", "目录嵌套超过 32 层"));
        return false;
    }
    if (strcmp(source_path, context->output) == 0) return true;
    if (++context->entry_count > XA_MAX_ENTRIES_INTERNAL)
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.too_many_entries", "归档条目超过 2048 项上限"));
        return false;
    }

    struct stat info;
    if (lstat(source_path, &info) != 0)
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.input_inaccessible", "输入路径不存在或无法访问"));
        return false;
    }
    if (S_ISREG(info.st_mode) && info.st_ino != 0 && (uint64_t)info.st_ino == context->output_inode &&
        (uint64_t)info.st_dev == context->output_device) return true;
    if (S_ISLNK(info.st_mode))
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.symlink_input_unsupported", "不支持将符号链接加入归档"));
        return false;
    }
    const char *name = base_name(source_path);
    if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.invalid_input_path", "无效的输入路径"));
        return false;
    }
    char archive_name[XA_PATH_MAX];
    bool directory = S_ISDIR(info.st_mode);
    if (!join_archive_name(archive_name, sizeof(archive_name), archive_parent, name,
                           directory && context->format == XA_FORMAT_TAR))
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.archive_path_too_long", "归档路径过长"));
        return false;
    }
    if (!is_safe_archive_name(archive_name) || !valid_utf8(archive_name))
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.unsafe_input_name", "输入文件名包含不安全的路径字符"));
        return false;
    }

    if (directory)
    {
        char directory_name[XA_PATH_MAX];
        if (!copy_text(directory_name, sizeof(directory_name), archive_name)) return false;
        if (context->format == XA_FORMAT_ZIP)
        {
            size_t length = strlen(directory_name);
            if (length == 0 || directory_name[length - 1] != '/')
            {
                if (length + 1 >= sizeof(directory_name)) return false;
                directory_name[length++] = '/';
                directory_name[length] = '\0';
            }
            if (!zip_write_entry(context, directory_name, NULL, 0, true)) return false;
        }
        else if (!write_tar_header(context, archive_name, 0, true)) return false;

        DIR *dir = opendir(source_path);
        if (dir == NULL)
        {
            set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.input_directory_read_failed", "无法读取输入目录"));
            return false;
        }
        bool ok = true;
        struct dirent *item;
        while (ok && (item = readdir(dir)) != NULL)
        {
            if (strcmp(item->d_name, ".") == 0 || strcmp(item->d_name, "..") == 0) continue;
            char child[XA_PATH_MAX];
            if (!join_path(child, sizeof(child), source_path, item->d_name))
            {
                set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.input_path_too_long", "输入路径过长"));
                ok = false;
                break;
            }
            char child_parent[XA_PATH_MAX];
            size_t parent_length = strlen(directory_name);
            if (parent_length > 0 && directory_name[parent_length - 1] == '/') directory_name[parent_length - 1] = '\0';
            if (!copy_text(child_parent, sizeof(child_parent), directory_name))
            {
                ok = false;
                break;
            }
            if (!create_entry(context, child, child_parent, depth + 1)) ok = false;
        }
        closedir(dir);
        return ok;
    }
    if (!S_ISREG(info.st_mode))
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.unsupported_input_type", "只支持普通文件和目录"));
        return false;
    }

    if (context->format == XA_FORMAT_ZIP)
    {
        if (info.st_size < 0) return false;
        return zip_write_entry(context, archive_name, source_path, (uint64_t)info.st_size, false);
    }

    if (info.st_size < 0 || (uint64_t)info.st_size > 077777777777ULL)
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.ustar_file_too_large", "文件超过 ustar 的 8 GiB 上限"));
        return false;
    }
    if (!write_tar_header(context, archive_name, (uint64_t)info.st_size, false)) return false;
    int fd = open(source_path, O_RDONLY);
    if (fd < 0)
    {
        set_error(context->error, context->error_size, xapi_Translate(xa_language, "xarchive.error.input_open_failed", "无法打开输入文件"));
        return false;
    }
    uint8_t buffer[8192];
    uint64_t remaining = (uint64_t)info.st_size;
    bool ok = true;
    while (remaining != 0)
    {
        size_t amount = remaining > sizeof(buffer) ? sizeof(buffer) : (size_t)remaining;
        if (!read_all(fd, buffer, amount) || !write_all(context->fd, buffer, amount))
        {
            ok = false;
            break;
        }
        remaining -= amount;
        context->bytes_written += amount;
    }
    close(fd);
    if (!ok) return false;
    size_t padding = (size_t)((512 - ((uint64_t)info.st_size & 511U)) & 511U);
    uint8_t zeros[512] = {};
    if (padding && !write_all(context->fd, zeros, padding)) return false;
    context->bytes_written += padding;
    return true;
}

static bool zip_write_central_directory(XaCreateContext *context)
{
    uint64_t central_offset = context->bytes_written;
    bool zip64 = false;
    for (uint32_t i = 0; i < context->zip_count; ++i)
    {
        XaZipEntry *entry = &context->zip_entries[i];
        bool large_offset = entry->local_offset >= 0xffffffffULL;
        bool extended = entry->zip64_sizes || large_offset;
        zip64 = zip64 || extended;
        uint8_t header[46] = {}, extra[28] = {};
        size_t extra_size = 4;
        if (entry->zip64_sizes)
        {
            put_u64(extra + extra_size, entry->size);
            put_u64(extra + extra_size + 8, entry->compressed_size);
            extra_size += 16;
        }
        if (large_offset) { put_u64(extra + extra_size, entry->local_offset); extra_size += 8; }
        if (extended) { put_u16(extra, 1); put_u16(extra + 2, (uint16_t)(extra_size - 4)); }
        else extra_size = 0;
        put_u32(header, 0x02014b50U);
        put_u16(header + 4, (uint16_t)((3 << 8) | (extended ? 45 : 20)));
        put_u16(header + 6, extended ? 45 : 20);
        put_u16(header + 8, entry->flags);
        put_u16(header + 10, entry->method);
        put_u16(header + 14, 0x21);
        put_u32(header + 16, entry->crc);
        put_u32(header + 20, entry->zip64_sizes ? 0xffffffffU : (uint32_t)entry->compressed_size);
        put_u32(header + 24, entry->zip64_sizes ? 0xffffffffU : (uint32_t)entry->size);
        put_u16(header + 28, (uint16_t)entry->name_size);
        put_u16(header + 30, (uint16_t)extra_size);
        put_u32(header + 38, entry->external_attributes);
        put_u32(header + 42, large_offset ? 0xffffffffU : (uint32_t)entry->local_offset);
        if (!context_write(context, header, sizeof(header)) ||
            !context_write(context, entry->name, entry->name_size) ||
            !context_write(context, extra, extra_size)) return false;
    }
    uint64_t central_size = context->bytes_written - central_offset;
    zip64 = zip64 || central_offset >= 0xffffffffULL || central_size >= 0xffffffffULL || context->zip_count >= 0xffff;
    if (zip64)
    {
        uint64_t end_offset = context->bytes_written;
        uint8_t end64[56] = {}, locator[20] = {};
        put_u32(end64, 0x06064b50U);
        put_u64(end64 + 4, 44);
        put_u16(end64 + 12, (uint16_t)((3 << 8) | 45));
        put_u16(end64 + 14, 45);
        put_u64(end64 + 24, context->zip_count);
        put_u64(end64 + 32, context->zip_count);
        put_u64(end64 + 40, central_size);
        put_u64(end64 + 48, central_offset);
        put_u32(locator, 0x07064b50U);
        put_u64(locator + 8, end_offset);
        put_u32(locator + 16, 1);
        if (!context_write(context, end64, sizeof(end64)) || !context_write(context, locator, sizeof(locator)))
            return false;
    }
    uint8_t end[22] = {};
    put_u32(end, 0x06054b50U);
    put_u16(end + 8, context->zip_count >= 0xffff ? 0xffff : (uint16_t)context->zip_count);
    put_u16(end + 10, context->zip_count >= 0xffff ? 0xffff : (uint16_t)context->zip_count);
    put_u32(end + 12, central_size >= 0xffffffffULL ? 0xffffffffU : (uint32_t)central_size);
    put_u32(end + 16, central_offset >= 0xffffffffULL ? 0xffffffffU : (uint32_t)central_offset);
    return context_write(context, end, sizeof(end));
}

static int detect_zip_fd(int fd, uint64_t file_size)
{
    if (file_size < 4) return XA_FORMAT_UNKNOWN;
    uint8_t signature[4];
    if (!read_at(fd, 0, signature, sizeof(signature))) return XA_FORMAT_UNKNOWN;
    return get_u32(signature) == 0x04034b50U || get_u32(signature) == 0x06054b50U ? XA_FORMAT_ZIP : XA_FORMAT_UNKNOWN;
}

static bool zip_find_eocd(int fd, uint64_t file_size, uint8_t end[22], uint64_t *end_offset, char *error,
                          size_t error_size)
{
    if (file_size < 22)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_header_incomplete", "ZIP 文件头不完整"));
        return false;
    }
    size_t tail_size = file_size < XA_ZIP_EOCD_SEARCH ? (size_t)file_size : XA_ZIP_EOCD_SEARCH;
    uint8_t *tail = (uint8_t *)malloc(tail_size);
    if (tail == NULL)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.out_of_memory", "内存不足"));
        return false;
    }
    uint64_t base = file_size - tail_size;
    bool found = read_at(fd, base, tail, tail_size) == true;
    size_t offset = tail_size - 22 + 1;
    if (found)
    {
        found = false;
        while (offset > 0)
        {
            --offset;
            if (offset + 22 <= tail_size && get_u32(tail + offset) == 0x06054b50U)
            {
                uint16_t comment_size = get_u16(tail + offset + 20);
                if (offset + 22 + comment_size == tail_size)
                {
                    memcpy(end, tail + offset, 22);
                    *end_offset = base + offset;
                    found = true;
                    break;
                }
            }
        }
    }
    free(tail);
    if (!found) set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_end_directory_missing", "找不到有效的 ZIP 目录结尾"));
    return found;
}

// ZIP64 fields appear in fixed order, but central records contain only those
// values whose classic fields are saturated. Local ZIP64 headers contain both
// sizes. Unknown extra fields remain skippable without trusting their lengths.
static bool zip_read_extra(int fd, uint64_t offset, uint16_t size, bool local,
                           uint64_t *unpacked, uint64_t *packed, uint64_t *local_offset,
                           uint32_t *disk, bool *zip64)
{
    bool need_unpacked = *unpacked == 0xffffffffULL, need_packed = *packed == 0xffffffffULL;
    bool need_offset = *local_offset == 0xffffffffULL, need_disk = *disk == 0xffffU;
    *zip64 = false;
    uint8_t *data = size ? (uint8_t *)malloc(size) : NULL;
    if (size && (data == NULL || !read_at(fd, offset, data, size))) { free(data); return false; }
    bool ok = true;
    for (size_t position = 0; ok && position < size;)
    {
        if (size - position < 4) { ok = false; break; }
        unsigned id = get_u16(data + position), length = get_u16(data + position + 2);
        position += 4;
        if (length > size - position) { ok = false; break; }
        if (id == 1)
        {
            if (*zip64) { ok = false; break; }
            *zip64 = true;
            const uint8_t *value = data + position;
            size_t used = 0;
            if (local || need_unpacked)
            {
                if (length - used < 8) { ok = false; break; }
                *unpacked = get_u64(value + used); used += 8;
            }
            if (local || need_packed)
            {
                if (length - used < 8) { ok = false; break; }
                *packed = get_u64(value + used); used += 8;
            }
            if (!local && need_offset)
            {
                if (length - used < 8) { ok = false; break; }
                *local_offset = get_u64(value + used); used += 8;
            }
            if (!local && need_disk)
            {
                if (length - used < 4) { ok = false; break; }
                *disk = get_u32(value + used);
            }
        }
        position += length;
    }
    free(data);
    return ok && (*zip64 || !(need_unpacked || need_packed || (!local && (need_offset || need_disk))));
}

static bool zip_read_entries(int fd, uint64_t file_size, XaZipEntry *entries, uint32_t *count, char *error,
                             size_t error_size)
{
    uint8_t end[22];
    uint64_t end_offset = 0;
    if (!zip_find_eocd(fd, file_size, end, &end_offset, error, error_size)) return false;
    uint64_t total = get_u16(end + 10), central_size = get_u32(end + 12), central_offset = get_u32(end + 16);
    uint64_t central_limit = end_offset;
    bool needs_zip64 = total == 0xffff || get_u16(end + 8) == 0xffff ||
                       central_size == 0xffffffffULL || central_offset == 0xffffffffULL;
    uint8_t locator[20];
    bool has_zip64 = end_offset >= sizeof(locator) &&
                     read_at(fd, end_offset - sizeof(locator), locator, sizeof(locator)) &&
                     get_u32(locator) == 0x07064b50U;
    if (has_zip64)
    {
        uint64_t offset = get_u64(locator + 8);
        uint8_t end64[56];
        uint64_t locator_offset = end_offset - sizeof(locator);
        if (get_u32(locator + 4) != 0 || get_u32(locator + 16) != 1 ||
            offset > locator_offset || locator_offset - offset < sizeof(end64) ||
            !read_at(fd, offset, end64, sizeof(end64)) || get_u32(end64) != 0x06064b50U ||
            get_u64(end64 + 4) < 44 || get_u64(end64 + 4) != locator_offset - offset - 12 ||
            get_u32(end64 + 16) != 0 || get_u32(end64 + 20) != 0 ||
            get_u64(end64 + 24) != get_u64(end64 + 32))
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip64_end_locator_or_disk_invalid", "ZIP64 目录结尾、定位器或磁盘编号无效"));
            return false;
        }
        total = get_u64(end64 + 32);
        central_size = get_u64(end64 + 40);
        central_offset = get_u64(end64 + 48);
        central_limit = offset;
    }
    else if (needs_zip64 || get_u16(end + 8) != total)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip64_directory_missing_or_multidisk", "ZIP 缺少有效 ZIP64 目录或使用了不支持的分卷格式"));
        return false;
    }
    if (get_u16(end + 4) != 0 || get_u16(end + 6) != 0 ||
        total > XA_MAX_ENTRIES_INTERNAL || central_offset > central_limit ||
        central_size > central_limit - central_offset)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_directory_invalid_or_too_many", "ZIP 目录损坏、使用分卷或条目超过 2048 项"));
        return false;
    }
    uint64_t position = central_offset, central_end = central_offset + central_size;
    for (uint32_t i = 0; i < (uint32_t)total; ++i)
    {
        uint8_t header[46];
        if (position > central_end || central_end - position < sizeof(header) ||
            !read_at(fd, position, header, sizeof(header)) || get_u32(header) != 0x02014b50U)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_directory_record_invalid", "ZIP central directory 记录无效"));
            return false;
        }
        uint16_t name_size = get_u16(header + 28), extra_size = get_u16(header + 30);
        uint64_t record_size = sizeof(header) + (uint64_t)name_size + extra_size + get_u16(header + 32);
        if (!name_size || name_size >= XA_PATH_MAX || record_size > central_end - position)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_filename_or_extra_length_invalid", "ZIP 文件名或扩展字段长度无效"));
            return false;
        }
        XaZipEntry *entry = &entries[i];
        memset(entry, 0, sizeof(*entry));
        if (!read_at(fd, position + sizeof(header), entry->name, name_size)) return false;
        entry->name_size = name_size;
        entry->crc = get_u32(header + 16);
        entry->compressed_size = get_u32(header + 20);
        entry->size = get_u32(header + 24);
        entry->local_offset = get_u32(header + 42);
        entry->zip64_sizes = entry->size == 0xffffffffULL || entry->compressed_size == 0xffffffffULL;
        uint32_t disk = get_u16(header + 34);
        bool zip64 = false;
        if (!zip_read_extra(fd, position + sizeof(header) + name_size, extra_size, false,
                            &entry->size, &entry->compressed_size, &entry->local_offset, &disk, &zip64) || disk != 0)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip64_extra_invalid", "ZIP64 扩展字段缺失、损坏或使用了分卷"));
            return false;
        }
        entry->method = get_u16(header + 10);
        entry->flags = get_u16(header + 8);
        entry->external_attributes = get_u32(header + 38);
        entry->data_limit = central_offset;
        unsigned unix_type = (entry->external_attributes >> 16) & S_IFMT;
        entry->is_dir = entry->name[name_size - 1] == '/' || (entry->external_attributes & 0x10U) != 0 ||
                        (header[5] == 3 && unix_type == S_IFDIR);
        char decoded_name[XA_PATH_MAX];
        if (memchr(entry->name, '\0', name_size) != NULL || !zip_entry_name(entry, decoded_name) ||
            !is_safe_archive_name(decoded_name))
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_unsafe_filename", "ZIP 中包含不安全或无效的文件名"));
            return false;
        }
        if ((entry->flags & ~(0x0800U | 0x0008U | 0x0006U)) != 0 ||
            (header[5] == 3 && unix_type && unix_type != S_IFREG && unix_type != S_IFDIR) ||
            (entry->method != 0 && entry->method != 8))
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_unsupported_features", "ZIP 使用不支持的加密、链接、压缩算法或标志"));
            return false;
        }
        if (entry->size > XA_OFFSET_MAX || entry->local_offset > central_offset ||
            central_offset - entry->local_offset < 30 ||
            entry->compressed_size > central_offset - entry->local_offset - 30)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_entry_size_or_offset_out_of_bounds", "ZIP 条目大小或 64 位偏移超出文件范围"));
            return false;
        }
        position += record_size;
    }
    if (position != central_end)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_directory_size_mismatch", "ZIP 目录大小与条目不匹配"));
        return false;
    }
    *count = (uint32_t)total;
    return true;
}

struct XaTarReader
{
    int fd;
    uint64_t file_size;
    uint64_t position;
    uint64_t data_offset;
    uint64_t size_override;
    unsigned headers;
    unsigned entries;
    bool has_size_override;
    char path_override[XA_PATH_MAX];
};

static bool decimal_number(const char *text, size_t length, uint64_t *out)
{
    if (!length) return false;
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i)
    {
        if (text[i] < '0' || text[i] > '9' || value > (~0ULL - (text[i] - '0')) / 10) return false;
        value = value * 10 + (text[i] - '0');
    }
    *out = value;
    return true;
}

// PAX record lengths include the decimal length, separator and final newline.
// Parse the bounded record itself, never trust a NUL inside archive metadata.
static bool tar_pax(XaTarReader *reader, const char *data, size_t size, bool global)
{
    size_t offset = 0;
    while (offset < size)
    {
        size_t space = offset;
        while (space < size && data[space] >= '0' && data[space] <= '9') ++space;
        uint64_t length = 0;
        if (space >= size || data[space] != ' ' ||
            !decimal_number(data + offset, space - offset, &length) ||
            length > size - offset || length < space - offset + 4) return false;
        size_t end = offset + (size_t)length;
        if (data[end - 1] != '\n') return false;
        size_t key = space + 1;
        size_t equal = key;
        while (equal < end - 1 && data[equal] != '=') ++equal;
        if (equal == end - 1) return false;
        size_t value = equal + 1;
        size_t value_size = end - 1 - value;
        if (memchr(data + key, '\0', end - 1 - key) != NULL) return false;
        if (equal - key >= 10 && memcmp(data + key, "GNU.sparse", 10) == 0) return false;
        if (equal - key == 4 && memcmp(data + key, "path", 4) == 0)
        {
            if (global || !value_size || value_size >= sizeof(reader->path_override)) return false;
            memcpy(reader->path_override, data + value, value_size);
            reader->path_override[value_size] = '\0';
        }
        else if (equal - key == 4 && memcmp(data + key, "size", 4) == 0)
        {
            if (global || !decimal_number(data + value, value_size, &reader->size_override)) return false;
            reader->has_size_override = true;
        }
        offset = end;
    }
    return true;
}

// Return 1 for a regular entry, 0 at the two zero end blocks, -1 on error.
// Both listing and extraction use this iterator so extended paths and payload
// boundaries are interpreted identically.
static int tar_next(XaTarReader *reader, XaEntry *entry, char *error, size_t error_size)
{
    for (;;)
    {
        uint8_t header[512];
        uint64_t position = reader->position;
        if (position > reader->file_size || reader->file_size - position < 512 ||
            !read_at(reader->fd, position, header, sizeof(header)))
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_truncated", "TAR 文件被截断"));
            return -1;
        }
        bool zero = true;
        for (unsigned i = 0; i < 512; ++i) if (header[i]) { zero = false; break; }
        if (zero)
        {
            if (reader->path_override[0] || reader->has_size_override ||
                reader->file_size - position < 1024 ||
                !read_at(reader->fd, position + 512, header, sizeof(header)))
            {
                set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_missing_end_or_entry", "TAR 缺少结束块或扩展头后的条目"));
                return -1;
            }
            for (unsigned i = 0; i < 512; ++i)
            {
                if (header[i])
                {
                    set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_end_block_invalid", "TAR 结束块无效"));
                    return -1;
                }
            }
            return 0;
        }
        if (++reader->headers > XA_MAX_ENTRIES_INTERNAL * 4)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_too_many_extended_headers", "TAR 扩展头过多"));
            return -1;
        }
        uint64_t checksum = 0, size = 0;
        if (!parse_octal(header + 148, 8, &checksum) || !parse_octal(header + 124, 12, &size))
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_header_field_invalid", "TAR 文件头字段无效"));
            return -1;
        }
        unsigned actual = 0;
        for (unsigned i = 0; i < 512; ++i) actual += i >= 148 && i < 156 ? ' ' : header[i];
        if (actual != checksum)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_header_checksum_invalid", "TAR 文件头校验和错误"));
            return -1;
        }
        uint8_t type = header[156];
        bool metadata = type == 'x' || type == 'g' || type == 'L';
        if (!metadata && reader->has_size_override) size = reader->size_override;
        uint64_t available = reader->file_size - position - 512;
        if (size > available || size > ~0ULL - 511 || ((size + 511) & ~511ULL) > available)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_data_out_of_bounds", "TAR 数据块超出文件范围"));
            return -1;
        }
        reader->data_offset = position + 512;
        reader->position = position + 512 + ((size + 511) & ~511ULL);
        if (metadata)
        {
            if (size == 0 || size > 65536)
            {
                set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_extended_header_size_invalid", "TAR 扩展头过大或无效"));
                return -1;
            }
            char *data = (char *)malloc((size_t)size + 1);
            bool ok = data != NULL && read_at(reader->fd, reader->data_offset, data, (size_t)size);
            if (ok)
            {
                data[size] = '\0';
                if (type == 'L')
                {
                    size_t length = strnlen(data, (size_t)size);
                    if (length && data[length - 1] == '\n') --length;
                    ok = length > 0 && length < sizeof(reader->path_override);
                    if (ok)
                    {
                        memcpy(reader->path_override, data, length);
                        reader->path_override[length] = '\0';
                    }
                }
                else ok = tar_pax(reader, data, (size_t)size, type == 'g');
            }
            free(data);
            if (!ok)
            {
                set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_extended_header_invalid_path_or_memory", "TAR 扩展头无效、路径过长或内存不足"));
                return -1;
            }
            continue;
        }
        if (type != 0 && type != '0' && type != '5')
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_unsupported_entry", "TAR 包含不支持的链接、设备或稀疏文件条目"));
            return -1;
        }
        memset(entry, 0, sizeof(*entry));
        size_t base_size = strnlen((const char *)header, 100);
        // GNU's old header uses bytes 345 onward for different fields.
        size_t prefix_size = memcmp(header + 257, "ustar", 5) == 0 && header[262] == 0 ?
                             strnlen((const char *)header + 345, 155) : 0;
        if (reader->path_override[0]) copy_text(entry->name, sizeof(entry->name), reader->path_override);
        else
        {
            size_t length = prefix_size + (prefix_size != 0) + base_size;
            if (!base_size || length >= sizeof(entry->name))
            {
                set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_path_invalid", "TAR 路径无效或过长"));
                return -1;
            }
            if (prefix_size)
            {
                memcpy(entry->name, header + 345, prefix_size);
                entry->name[prefix_size++] = '/';
            }
            memcpy(entry->name + prefix_size, header, base_size);
        }
        reader->path_override[0] = '\0';
        reader->has_size_override = false;
        if (!is_safe_archive_name(entry->name) || !valid_utf8(entry->name) ||
            ++reader->entries > XA_MAX_ENTRIES_INTERNAL)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_unsafe_path_or_too_many_entries", "TAR 包含不安全的路径或条目超过 2048 项"));
            return -1;
        }
        entry->is_dir = type == '5' || entry->name[strlen(entry->name) - 1] == '/';
        entry->size = size;
        entry->packed_size = size;
        if (entry->is_dir && size)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_directory_data_invalid", "TAR 目录包含无效的数据块"));
            return -1;
        }
        return 1;
    }
}

static int xa_list_tar_fd(int fd, uint64_t file_size, XaEntry *entries, size_t capacity, size_t *count,
                          char *error, size_t error_size)
{
    XaTarReader reader = {};
    reader.fd = fd;
    reader.file_size = file_size;
    XaEntry entry;
    int result;
    while ((result = tar_next(&reader, &entry, error, error_size)) > 0)
    {
        if (*count >= capacity)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_list_capacity_exceeded", "TAR 条目超过列表容量"));
            return -1;
        }
        entries[(*count)++] = entry;
    }
    return result;
}

static int xa_list_zip_fd(int fd, uint64_t file_size, XaEntry *entries, size_t capacity, size_t *count,
                          char *error, size_t error_size)
{
    XaZipEntry *zip_entries = (XaZipEntry *)calloc(XA_MAX_ENTRIES_INTERNAL, sizeof(XaZipEntry));
    if (zip_entries == NULL)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.out_of_memory", "内存不足"));
        return -1;
    }
    uint32_t total = 0;
    bool ok = zip_read_entries(fd, file_size, zip_entries, &total, error, error_size);
    if (ok && total > capacity)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_display_limit_exceeded", "ZIP 文件条目超过界面显示上限"));
        ok = false;
    }
    if (ok)
    {
        for (uint32_t i = 0; i < total; ++i)
        {
            zip_entry_name(&zip_entries[i], entries[i].name);
            entries[i].size = zip_entries[i].size;
            entries[i].packed_size = zip_entries[i].compressed_size;
            entries[i].is_dir = zip_entries[i].is_dir;
        }
        *count = total;
    }
    free(zip_entries);
    return ok ? 0 : -1;
}

int xa_detect_format(const char *path)
{
    if (path == NULL) return XA_FORMAT_UNKNOWN;
    struct stat source;
    int fd = stat(path, &source) == 0 && S_ISREG(source.st_mode) ? open(path, O_RDONLY) : -1;
    if (fd >= 0)
    {
        struct stat info;
        int format = fstat(fd, &info) == 0 ? detect_zip_fd(fd, (uint64_t)info.st_size) : XA_FORMAT_UNKNOWN;
        close(fd);
        if (format == XA_FORMAT_ZIP) return format;
    }
    if (is_zip_path(path)) return XA_FORMAT_ZIP;
    if (is_tar_path(path)) return XA_FORMAT_TAR;
    return XA_FORMAT_UNKNOWN;
}

int xa_list_archive(const char *path, XaEntry *entries, size_t capacity, size_t *count, char *error, size_t error_size)
{
    if (error != NULL && error_size) error[0] = '\0';
    if (path == NULL || count == NULL || (entries == NULL && capacity != 0)) return -1;
    *count = 0;
    struct stat source;
    if (stat(path, &source) != 0 || !S_ISREG(source.st_mode))
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.archive_not_readable_file", "归档路径不是可读取的普通文件"));
        return -1;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.archive_open_failed", "无法打开归档文件"));
        return -1;
    }
    struct stat info;
    if (fstat(fd, &info) != 0 || info.st_size < 0)
    {
        close(fd);
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.archive_stat_failed", "无法读取归档文件信息"));
        return -1;
    }
    int format = detect_zip_fd(fd, (uint64_t)info.st_size);
    int result;
    if (format == XA_FORMAT_ZIP)
        result = xa_list_zip_fd(fd, (uint64_t)info.st_size, entries, capacity, count, error, error_size);
    else
    {
        if (lseek(fd, 0, SEEK_SET) < 0) result = -1;
        else result = xa_list_tar_fd(fd, (uint64_t)info.st_size, entries, capacity, count, error, error_size);
    }
    close(fd);
    return result;
}

int xa_create_archive(const char *output, int format, const char *const *paths, size_t path_count,
                      char *error, size_t error_size)
{
    if (error != NULL && error_size != 0) error[0] = '\0';
    if (output == NULL || paths == NULL || path_count == 0 || (format != XA_FORMAT_ZIP && format != XA_FORMAT_TAR))
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.invalid_create_arguments", "创建参数无效"));
        return -1;
    }
    char output_path[XA_PATH_MAX];
    if (path_count > XA_MAX_ENTRIES_INTERNAL || !absolute_path(output_path, sizeof(output_path), output))
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.invalid_output_or_too_many_inputs", "输出路径无效或输入条目过多"));
        return -1;
    }
    // Refuse an existing output before opening it. In particular, selecting the
    // archive itself must never truncate the source and then report success.
    // Native VFS backends may not implement O_EXCL; keep this explicit check in
    // addition to that flag so their existing files are preserved as well.
    struct stat existing;
    if (lstat(output_path, &existing) == 0)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.output_exists", "输出归档已存在，请使用其他文件名"));
        return -1;
    }
    int fd = open(output_path, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0644);
    if (fd < 0)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.output_create_failed", "无法创建输出归档（文件已存在或目录不可写）"));
        return -1;
    }
    XaCreateContext context = {};
    context.fd = fd;
    context.format = format;
    context.error = error;
    context.error_size = error_size;
    struct stat output_info;
    if (fstat(fd, &output_info) == 0)
    {
        context.output_inode = output_info.st_ino;
        context.output_device = output_info.st_dev;
    }
    if (!copy_text(context.output, sizeof(context.output), output_path))
    {
        close(fd);
        unlink(output);
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.output_path_too_long", "输出路径过长"));
        return -1;
    }
    if (format == XA_FORMAT_ZIP)
    {
        context.zip_entries = (XaZipEntry *)calloc(XA_MAX_ENTRIES_INTERNAL, sizeof(XaZipEntry));
        if (context.zip_entries == NULL)
        {
            close(fd);
            unlink(output);
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.out_of_memory", "内存不足"));
            return -1;
        }
    }

    bool ok = true;
    for (size_t i = 0; i < path_count && ok; ++i)
    {
        char source[XA_PATH_MAX];
        if (!absolute_path(source, sizeof(source), paths[i]) || strcmp(source, output_path) == 0)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.input_invalid_or_is_output", "输入路径无效或与输出归档相同"));
            ok = false;
            break;
        }
        for (size_t prior = 0; prior < i && ok; ++prior)
        {
            char previous[XA_PATH_MAX];
            if (!absolute_path(previous, sizeof(previous), paths[prior]) ||
                strcmp(base_name(previous), base_name(source)) == 0)
            {
                set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.duplicate_top_level_name", "多个输入具有相同的顶层文件名"));
                ok = false;
            }
        }
        if (ok) ok = create_entry(&context, source, "", 0);
    }
    if (ok && format == XA_FORMAT_TAR)
    {
        uint8_t ending[1024] = {};
        ok = write_all(fd, ending, sizeof(ending));
    }
    else if (ok && format == XA_FORMAT_ZIP)
    {
        ok = zip_write_central_directory(&context);
    }
    free(context.zip_entries);
    if (close(fd) != 0) ok = false;
    if (!ok)
    {
        unlink(output);
        if (error != NULL && error_size != 0 && error[0] == '\0') set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.archive_write_failed", "写入归档失败"));
        return -1;
    }
    return 0;
}

static bool zip_check_descriptor(int fd, uint64_t offset, uint64_t limit,
                                 const XaZipEntry *entry, bool zip64)
{
    if (offset > limit) return false;
    uint8_t data[24];
    size_t size = limit - offset > sizeof(data) ? sizeof(data) : (size_t)(limit - offset);
    if (!read_at(fd, offset, data, size)) return false;
    // The signature is optional; CRC itself can also equal that signature.
    for (unsigned prefix = 0; prefix <= 4; prefix += 4)
    {
        if (prefix && (size < 4 || get_u32(data) != 0x08074b50U)) continue;
        size_t length = zip64 ? 20 : 12;
        if (size < prefix + length || get_u32(data + prefix) != entry->crc) continue;
        uint64_t packed = zip64 ? get_u64(data + prefix + 4) : get_u32(data + prefix + 4);
        uint64_t unpacked = zip64 ? get_u64(data + prefix + 12) : get_u32(data + prefix + 8);
        if (packed == entry->compressed_size && unpacked == entry->size) return true;
    }
    return false;
}

static bool extract_zip_entry(int fd, uint64_t archive_size, const XaZipEntry *entry, const char *destination,
                              char *error, size_t error_size)
{
    char output_path[XA_PATH_MAX], entry_name[XA_PATH_MAX];
    if (!zip_entry_name(entry, entry_name))
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_filename_too_long", "ZIP 文件名过长"));
        return false;
    }
    size_t name_size = strlen(entry_name);
    if (entry->is_dir && name_size && entry_name[name_size - 1] == '/') entry_name[name_size - 1] = '\0';
    if (!is_safe_archive_name(entry_name) ||
        (destination && !make_output_path(output_path, sizeof(output_path), destination, entry_name)))
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_unsafe_or_long_path", "ZIP 中包含不安全或过长的路径"));
        return false;
    }
    if (entry->is_dir && entry->size)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_directory_data_invalid", "ZIP 目录包含无效的数据块"));
        return false;
    }
    uint8_t local[30];
    uint64_t limit = entry->data_limit;
    if (limit > archive_size || entry->local_offset > limit || limit - entry->local_offset < sizeof(local) ||
        !read_at(fd, entry->local_offset, local, sizeof(local)) || get_u32(local) != 0x04034b50U ||
        get_u16(local + 8) != entry->method || get_u16(local + 6) != entry->flags)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_local_header_invalid", "ZIP 本地文件头无效"));
        return false;
    }
    uint16_t local_name_size = get_u16(local + 26), extra_size = get_u16(local + 28);
    uint64_t data_offset = entry->local_offset + sizeof(local);
    char local_name[XA_PATH_MAX];
    if (local_name_size != entry->name_size || local_name_size >= sizeof(local_name) ||
        (uint64_t)local_name_size + extra_size > limit - data_offset ||
        !read_at(fd, data_offset, local_name, local_name_size) || memcmp(local_name, entry->name, local_name_size) != 0)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_local_filename_mismatch", "ZIP 本地文件名或长度与目录不匹配"));
        return false;
    }
    uint64_t local_size = get_u32(local + 22), local_packed = get_u32(local + 18), ignored_offset = 0;
    uint32_t ignored_disk = 0;
    bool local_zip64 = false;
    if (!zip_read_extra(fd, data_offset + local_name_size, extra_size, true,
                        &local_size, &local_packed, &ignored_offset, &ignored_disk, &local_zip64) ||
        (!(entry->flags & 8U) && (get_u32(local + 14) != entry->crc ||
                                 local_size != entry->size || local_packed != entry->compressed_size)))
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_local_metadata_mismatch", "ZIP 本地大小、CRC 或 ZIP64 扩展字段与目录不匹配"));
        return false;
    }
    data_offset += local_name_size + extra_size;
    if (entry->compressed_size > limit - data_offset || lseek(fd, (off_t)data_offset, SEEK_SET) < 0)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_data_out_of_bounds", "ZIP 压缩数据超出文件范围"));
        return false;
    }
    int out_fd = -1;
    if (destination && !entry->is_dir)
    {
        struct stat existing;
        if (!ensure_parent_directory(output_path) || lstat(output_path, &existing) == 0)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.extracted_file_exists_or_directory_unavailable", "解压文件已存在或目标目录不可用"));
            return false;
        }
        out_fd = open(output_path, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0644);
        if (out_fd < 0) { set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.extracted_file_create_failed", "无法创建解压文件")); return false; }
    }
    XaFileStream input = {fd, entry->compressed_size, 0, 0, false};
    XaFileStream output = {out_fd, entry->size, 0, 0, true};
    bool ok;
    if (entry->method == 8)
        ok = xa_deflate_decompress_stream(stream_read, &input, entry->compressed_size,
                                          stream_write, &output, entry->size) == 0;
    else
    {
        ok = entry->compressed_size == entry->size;
        uint8_t buffer[8192];
        while (ok && input.remaining)
        {
            ssize_t got = stream_read(&input, buffer, sizeof(buffer));
            ok = got > 0 && stream_write(&output, buffer, (size_t)got) == 0;
        }
    }
    if (ok) ok = !input.remaining && !output.remaining && output.crc == entry->crc;
    if (ok && (entry->flags & 8U))
        ok = zip_check_descriptor(fd, data_offset + entry->compressed_size, limit, entry,
                                   local_zip64 || entry->zip64_sizes);
    if (out_fd >= 0 && close(out_fd) != 0) ok = false;
    if (!ok)
    {
        if (out_fd >= 0) unlink(output_path);
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.zip_decompress_or_integrity_failed", "ZIP 流式解压、长度、描述符或 CRC 校验失败"));
        return false;
    }
    if (entry->is_dir && destination && !ensure_directory(output_path))
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.extract_directory_failed_or_symlink", "无法创建解压目录或路径包含符号链接"));
        return false;
    }
    return true;
}

static bool extract_tar_fd(int fd, uint64_t archive_size, const char *destination, char *error, size_t error_size)
{
    XaTarReader reader = {};
    reader.fd = fd;
    reader.file_size = archive_size;
    XaEntry entry;
    int result;
    while ((result = tar_next(&reader, &entry, error, error_size)) > 0)
    {
        if (destination == NULL) continue; // Headers, types and bounds were validated by tar_next.
        size_t length = strlen(entry.name);
        while (length > 1 && entry.name[length - 1] == '/') entry.name[--length] = '\0';
        char output[XA_PATH_MAX];
        if (!make_output_path(output, sizeof(output), destination, entry.name))
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_extract_path_invalid", "TAR 解压路径过长或无效"));
            return false;
        }
        if (entry.is_dir)
        {
            if (ensure_directory(output)) continue;
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_directory_create_failed_or_symlink", "无法创建 TAR 目录或路径包含符号链接"));
            return false;
        }
        if (!ensure_parent_directory(output))
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.extract_directory_failed_or_symlink", "无法创建解压目录或路径包含符号链接"));
            return false;
        }
        struct stat existing;
        if (lstat(output, &existing) == 0)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.extract_target_exists", "解压目标文件已存在，请选择其他目录"));
            return false;
        }
        int out_fd = open(output, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0644);
        if (out_fd < 0)
        {
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.extracted_file_exists_or_unwritable", "无法创建解压文件（文件已存在或目录不可写）"));
            return false;
        }
        uint8_t buffer[8192];
        uint64_t remaining = entry.size;
        bool ok = lseek(fd, (off_t)reader.data_offset, SEEK_SET) >= 0;
        while (ok && remaining)
        {
            size_t amount = remaining > sizeof(buffer) ? sizeof(buffer) : (size_t)remaining;
            ok = read_all(fd, buffer, amount) && write_all(out_fd, buffer, amount);
            remaining -= amount;
        }
        if (close(out_fd) != 0) ok = false;
        if (!ok)
        {
            unlink(output);
            set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.tar_read_or_write_failed", "读取 TAR 数据或写入文件失败"));
            return false;
        }
    }
    return result == 0;
}

static int process_archive(const char *archive, const char *destination, char *error, size_t error_size)
{
    if (error != NULL && error_size != 0) error[0] = '\0';
    if (archive == NULL || (destination != NULL && destination[0] == '\0'))
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.invalid_extract_arguments", "解压参数无效"));
        return -1;
    }
    struct stat source;
    if (stat(archive, &source) != 0 || !S_ISREG(source.st_mode))
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.archive_not_readable_file", "归档路径不是可读取的普通文件"));
        return -1;
    }
    int fd = open(archive, O_RDONLY);
    if (fd < 0)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.archive_open_failed", "无法打开归档文件"));
        return -1;
    }
    struct stat info;
    if (fstat(fd, &info) != 0 || info.st_size < 0 || (destination != NULL && !ensure_directory(destination)))
    {
        close(fd);
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.archive_info_or_destination_failed", "无法读取归档信息或创建目标目录"));
        return -1;
    }
    int format = detect_zip_fd(fd, (uint64_t)info.st_size);
    bool ok;
    if (format == XA_FORMAT_ZIP)
    {
        XaZipEntry *entries = (XaZipEntry *)calloc(XA_MAX_ENTRIES_INTERNAL, sizeof(XaZipEntry));
        uint32_t count = 0;
        ok = entries != NULL && zip_read_entries(fd, (uint64_t)info.st_size, entries, &count, error, error_size);
        for (uint32_t i = 0; ok && i < count; ++i)
            ok = extract_zip_entry(fd, (uint64_t)info.st_size, &entries[i], destination, error, error_size);
        free(entries);
    }
    else
    {
        ok = lseek(fd, 0, SEEK_SET) >= 0 &&
             extract_tar_fd(fd, (uint64_t)info.st_size, destination, error, error_size);
    }
    close(fd);
    if (!ok && error != NULL && error_size != 0 && error[0] == '\0') set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.extract_failed", "解压失败"));
    return ok ? 0 : -1;
}

int xa_extract_archive(const char *archive, const char *destination, char *error, size_t error_size)
{
    if (destination == NULL)
    {
        set_error(error, error_size, xapi_Translate(xa_language, "xarchive.error.extract_directory_required", "请指定解压目录"));
        return -1;
    }
    return process_archive(archive, destination, error, error_size);
}

int xa_test_archive(const char *archive, char *error, size_t error_size)
{
    return process_archive(archive, NULL, error, error_size);
}
