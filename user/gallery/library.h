#pragma once

#include <dirent.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/stat.h>

namespace gallery {

static const int      PATH_BYTES     = 1024;
static const unsigned MAX_ITEMS      = 32768;
static const uint64_t MAX_FILE_BYTES = 64ULL * 1024 * 1024;

// The native stdio ABI defines READ/WRITE macros. Keep these names distinct so
// every translation unit uses the same independent authorization bits.
enum Access
{
    ACCESS_READ   = 1,
    ACCESS_WRITE  = 2,
    ACCESS_REMOVE = 4
};

// Return zero or a negative errno. The application supplies trusted XAPI
// consent; the library never infers authorization from a selected pathname.
struct Authorization
{
    void *context;
    int (*album)(void *context, unsigned access);
    int (*source)(void *context, const char *path);
};

struct Item
{
    char    *path;     // Relative to the authenticated user's picture directory.
    char    *original; // Validated original relative path for a trash entry.
    int64_t  modified;
    uint64_t bytes;
    bool     directory, selected;

    const char *name() const;
};

bool        copy_text(char *out, size_t capacity, const char *text);
bool        join_path(char *out, size_t capacity, const char *directory, const char *name);
const char *basename(const char *path);
bool        valid_name(const char *name);
bool        valid_relative(const char *path, bool allow_empty = false);
bool        matches_name(const char *filename, const char *query);
bool        direct_child(const char *path, const char *directory);
void        parent_path(char *path);
bool        format_date(int64_t timestamp, char *out, size_t capacity,
                        const char *format = "%04d-%02u-%02u");

class Library {
  public:
    Library();
    ~Library();
    bool initialize(const char *directory, Authorization authorization);
    int  begin_scan(bool deleted);
    // At most budget directory entries are processed per UI iteration.
    bool scan_step(unsigned budget = 32);
    void stop_scan();
    bool scanning() const
    {
        return depth != 0;
    }
    bool deleted() const
    {
        return trash_view;
    }
    unsigned count() const
    {
        return item_count;
    }
    Item &item(unsigned index)
    {
        return items[index];
    }
    const Item &item(unsigned index) const
    {
        return items[index];
    }
    const char *directory() const
    {
        return root;
    }
    bool absolute(const char *relative, char *out) const;

    int create_album(const char *parent, const char *name);
    int rename_item(const Item &source, const char *name);
    int move_item(const Item &source, const char *album);
    int import_file(const char *source, const char *album, char *created);
    int save_copy(const unsigned char *data, size_t length, const char *album, const char *name, char *created);
    int trash_item(const Item &source);
    int restore_item(const Item &source, char *created);
    int remove_item(const Item &source);
    int remove_empty_album(const Item &source);

    int  error;
    // A failed cleanup never hides the location of a retained partial file.
    char recovery[PATH_BYTES];

  private:
    struct Frame
    {
        DIR *handle;
        char relative[PATH_BYTES];
    };
    Frame         frames[32];
    unsigned      depth;
    Item         *items;
    unsigned      item_count, capacity, sequence;
    bool          trash_view;
    char          root[PATH_BYTES];
    Authorization auth;

    int  require(unsigned access);
    void clear();
    int  push(const char *relative);
    bool append(const char *relative, const char *original, const struct stat &st);
    // Walk every component without following symlinks. VFS remains the final
    // authority, including when another process changes a path after this check.
    int  check_path(const char *relative, bool directory, bool internal = false) const;
    int  directory_busy(const char *relative) const;
    int  ensure_directories(const char *relative, bool internal = false);
    int  temporary(const char *album, char *relative);
    int  reserve(const char *album, const char *name, bool numbered, bool directory, char *relative);
    int  publish(const char *temporary, const char *album, const char *name, char *created);
    void cleanup(const char *relative, bool directory = false);
    bool read_original(const char *slot, char *original) const;
    void clean_slot(const char *path);
    Library(const Library &);
    Library &operator=(const Library &);
};

} // namespace gallery
