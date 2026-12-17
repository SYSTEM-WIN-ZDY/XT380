#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#define MIN(a, b) std::min((a), (b))
enum ProcessCredentialSource { XPCS_SESSION, XPCS_VISITOR, XPCS_INHERIT };
static constexpr const char *XJ380_FILE_DIALOG_PATH = "/apps/system/filedlg/filedlg.elf";
static constexpr int XJ380_FILE_DIALOG_RESULT_FD = 3;
static constexpr size_t XAPI_USER_STRING_MAX = 4096, XAPI_USER_PATH_MAX = 4096;
struct page_directory_t {};
struct Node { std::string payload; };
using vfs_node_t = Node *;
struct Process { page_directory_t *pagedir; };
static page_directory_t directory;
static Process process{&directory};
struct Task { Process *parent_group; };
static Task task{&process};
static Task *get_current_task() { return &task; }
struct ProcessLaunchOptions
{
    ProcessCredentialSource credentials = XPCS_SESSION;
    bool file_dialog = false;
    vfs_node_t result_writer = nullptr;
};
static int endpoints, launches, launch_depth, loader_error, wait_error, pipe_error;
static int caller_permissions = 96; // Visitor: deliberately no NV, SV or SR.
static bool final_copy_error;
static vfs_node_t pending_writer, pending_reader;
static std::string selection;
static int vfs_close(vfs_node_t node) { delete node; --endpoints; return 0; }
struct PermissionDialogReaderScope
{
    vfs_node_t node;
    explicit PermissionDialogReaderScope(vfs_node_t reader) : node(reader) {}
    ~PermissionDialogReaderScope() { vfs_close(node); }
};
struct PermissionDialogLaunchScope
{
    PermissionDialogLaunchScope() { ++launch_depth; }
    ~PermissionDialogLaunchScope() { --launch_depth; }
};
static bool user_range_mapped(page_directory_t *, void *pointer, size_t)
{ return (uintptr_t)pointer >= 4096; }
static int xapi_copy_string_from_user(char **out, const char *source, size_t)
{
    if ((uintptr_t)source < 4096) return -EFAULT;
    *out = strdup(source);
    return 0;
}
static int pipefs_create_pair(vfs_node_t *reader, vfs_node_t *writer)
{
    if (pipe_error) return pipe_error;
    *reader = pending_reader = new Node;
    *writer = new Node;
    endpoints += 2;
    return 0;
}
static int create_user_process_with_options(char *path, Process *parent, char **argv,
                                             const ProcessLaunchOptions &options)
{
    assert(parent == &process && !strcmp(path, XJ380_FILE_DIALOG_PATH));
    assert(launch_depth == 1 && options.credentials == XPCS_VISITOR && options.file_dialog);
    assert(!strcmp(argv[4], "3") && !argv[5] && options.result_writer);
    assert(caller_permissions == 96); // The API never widens its caller.
    ++launches;
    if (loader_error)
    {
        vfs_close(options.result_writer);
        return loader_error;
    }
    pending_writer = options.result_writer;
    return 42;
}
static void switch_page_directory(page_directory_t *pd) { assert(pd == &directory); }
static uint64_t p_xapi_wait_process_exit(uint64_t pid)
{
    assert(pid == 42 && !launch_depth && pending_writer);
    pending_reader->payload = selection;
    vfs_close(pending_writer);
    pending_writer = nullptr;
    return wait_error ? (uint64_t)wait_error : pid;
}
static size_t vfs_read(vfs_node_t reader, void *out, size_t offset, size_t capacity)
{
    assert(!offset && !pending_writer && !launch_depth);
    size_t size = std::min(capacity, reader->payload.size());
    memcpy(out, reader->payload.data(), size);
    return size;
}
static int vfs_last_error() { return 0; }
static bool copy_to_user_pagedir(page_directory_t *pd, void *out, const void *in, size_t bytes)
{
    assert(pd == &directory && !launch_depth);
    if (final_copy_error) return false;
    memcpy(out, in, bytes);
    return true;
}
#include "production.inc"

static int64_t pick(char *out, size_t size, const char *title = "Select", const char *path = "/system")
{
    int64_t result = (int64_t)do_xapi_FileDialog(0, (uint64_t)title, (uint64_t)path, (uint64_t)out, size);
    assert(!endpoints && !launch_depth && caller_permissions == 96);
    return result;
}

int main()
{
    char out[256];
    selection = "/system/kernel.krl";
    assert(pick(out, sizeof(out)) == 0 && selection == out && launches == 1);
    selection = "/users/another/settings.json";
    assert(pick(out, sizeof(out)) == 0 && selection == out);
    assert(pick(out, 4) == 0 && !strcmp(out, "/us"));
    assert(pick(out, 1) == 0 && !out[0]);
    selection.clear();
    assert(pick(out, sizeof(out)) == 0 && !out[0]);
    int before = launches;
    assert(pick(nullptr, sizeof(out)) == -EINVAL && launches == before);
    assert(pick(out, 0) == -EINVAL && launches == before);
    assert(pick((char *)1, sizeof(out)) == -EFAULT && launches == before);
    assert(pick(out, sizeof(out), (char *)1) == -EFAULT && launches == before);
    assert(pick(out, sizeof(out), "copied-title", (char *)1) == -EFAULT && launches == before);
    pipe_error = -ENOMEM;
    assert(pick(out, sizeof(out)) == -ENOMEM && launches == before);
    pipe_error = 0;
    loader_error = -ENOENT;
    assert(pick(out, sizeof(out)) == -ENOENT);
    loader_error = 0;
    wait_error = -ECHILD;
    assert(pick(out, sizeof(out)) == -ECHILD);
    wait_error = 0;
    final_copy_error = true;
    assert(pick(out, sizeof(out)) == -EFAULT);
    final_copy_error = false;
    selection.assign(255, 'x');
    for (int i = 0; i < 20; ++i) assert(pick(out, sizeof(out)) == 0 && selection == out);
    puts("no-NV picker, private results, cancellation, truncation and failure cleanup passed");
}
