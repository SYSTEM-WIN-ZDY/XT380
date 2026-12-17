#include <x3api.h>
#include <krlibc.h>
#include "fm_proto.h"

bool get_file_type(const char *name, char *type, size_t capacity)
{
    if (type == NULL || capacity == 0) return false;
    type[0] = '\0';
    if (name == NULL) return false;
    const char *base = name, *dot = NULL;
    for (const char *p = name; *p; ++p)
    {
        if (*p == '/' || *p == '\\') { base = p + 1; dot = NULL; }
        else if (*p == '.') dot = p;
    }
    if (dot == NULL || dot == base || dot[1] == '\0') return false;
    size_t length = strlen(dot + 1);
    if (length >= capacity) return false;
    for (size_t i = 0; i < length; ++i)
    {
        char ch = dot[i + 1];
        type[i] = ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
    }
    type[length] = '\0';
    return true;
}

bool cat_path(const char *folder_name)
{
    if (folder_name == NULL) return false;
    size_t used = strlen(current_path), length = strlen(folder_name);
    bool separator = used != 0 && current_path[used - 1] != '/';
    if (used + separator + length >= sizeof(current_path)) return false;
    if (separator) current_path[used++] = '/';
    memcpy(current_path + used, folder_name, length + 1);
    return true;
}

void revert_path(char *path)
{
    if (path == NULL || path[0] == '\0') return;
    record_current_path();
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/') --length;
    while (length > 1 && path[length - 1] != '/') --length;
    if (length > 1) --length;
    path[length] = '\0';
}

void record_current_path()
{
    if (path_p + 1 == path_r) path_r++;
    if (path_r == 20) path_r = 0;

    strcpy(path_his[path_p], current_path);
    path_p++;

    if (path_p == 20) path_p = 0;
    
    choosing_index = -1;
}
