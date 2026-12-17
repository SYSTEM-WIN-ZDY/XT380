#pragma once

#include <sys/types.h>
#include <stdint.h>

#define XA_PATH_MAX 1024
#define XA_ENTRY_NAME_MAX XA_PATH_MAX
#define XA_MAX_ENTRIES 2048

struct XaEntry
{
    char name[XA_ENTRY_NAME_MAX];
    uint64_t size;
    uint64_t packed_size;
    uint8_t is_dir;
};

enum XaFormat
{
    XA_FORMAT_UNKNOWN = 0,
    XA_FORMAT_ZIP = 1,
    XA_FORMAT_TAR = 2
};

int xa_detect_format(const char *path);
int xa_list_archive(const char *path, XaEntry *entries, size_t capacity, size_t *count, char *error, size_t error_size);
int xa_create_archive(const char *output, int format, const char *const *paths, size_t path_count,
                      char *error, size_t error_size);
int xa_extract_archive(const char *archive, const char *destination, char *error, size_t error_size);
int xa_test_archive(const char *archive, char *error, size_t error_size);

// Use the application language for user-facing archive errors.
void xa_set_language(int language);
