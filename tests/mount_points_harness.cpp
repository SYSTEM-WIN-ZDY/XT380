#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <xmount.h>

struct page_directory_t {};
struct vfs_node;
struct cell { void *data; cell *next; };
using list_t = cell *;
using vfs_node_t = vfs_node *;
struct vfs_node
{
    bool is_mount;
    unsigned type;
    const char *name;
    vfs_node_t parent;
    list_t child;
};
constexpr unsigned file_dir = 2, file_delete = 0x4000, file_unlinked = 0x8000, file_symlink = 0x10;
constexpr unsigned IME_FILE_STAT = 8;
static page_directory_t pagedir;
static vfs_node_t rootdir;
static std::deque<vfs_node> nodes;
static std::deque<std::string> names;
static std::deque<cell> cells;
static std::map<std::string, vfs_node_t> lookups;
static std::map<vfs_node_t, std::string> paths;
static std::set<vfs_node_t> denied, gone;
static bool locked, no_pagedir, bad_copy;
static unsigned opens, closes, copies, pins;

static void vfs_child_lock() { assert(!locked); locked = true; }
static void vfs_child_unlock() { assert(locked); locked = false; }
static size_t xapi_strnlen(const char *text, size_t capacity) { return strnlen(text, capacity); }
static page_directory_t *xapi_current_pagedir() { assert(!locked); return no_pagedir ? nullptr : &pagedir; }
static vfs_node_t vfs_open(const char *path)
{
    assert(!locked);
    ++opens;
    auto found = lookups.find(path);
    if (found == lookups.end()) return nullptr;
    if (gone.count(found->second)) found->second->is_mount = false;
    ++pins;
    return found->second;
}
static bool vfs_check_access(vfs_node_t node, const char *, unsigned access)
{
    assert(!locked && pins && access == IME_FILE_STAT);
    return !denied.count(node);
}
static void vfs_close(vfs_node_t node) { assert(!locked && node && pins); --pins; ++closes; }
static bool copy_to_user_pagedir(page_directory_t *directory, void *out, const void *in, size_t bytes)
{
    assert(!locked && !pins && directory == &pagedir && bytes <= XMOUNT_MAX_POINTS * sizeof(XMountPoint));
    ++copies;
    if (bad_copy || uintptr_t(out) < 4096) return false;
    memcpy(out, in, bytes);
    return true;
}

#include <mount_points.inc>

static vfs_node_t add(vfs_node_t parent, const std::string &name, bool mounted = false, unsigned type = file_dir)
{
    names.push_back(name);
    nodes.push_back({mounted, type, names.back().c_str(), parent, nullptr});
    vfs_node_t node = &nodes.back();
    if (parent)
    {
        cells.push_back({node, nullptr});
        list_t *tail = &parent->child;
        while (*tail) tail = &(*tail)->next;
        *tail = &cells.back();
    }
    std::string path = parent ? paths[parent] + (parent == rootdir ? "" : "/") + name : "/";
    lookups[path] = node;
    paths[node] = path;
    return node;
}

static void reset(bool mounted_root = true)
{
    assert(!locked && !pins);
    nodes.clear(); names.clear(); cells.clear(); lookups.clear(); paths.clear(); denied.clear(); gone.clear();
    no_pagedir = bad_copy = false;
    opens = closes = copies = 0;
    rootdir = add(nullptr, "", mounted_root);
}

static int query(XMountPoint *out, unsigned capacity = XMOUNT_MAX_POINTS)
{
    return (int64_t)do_xapi_EnumMountPoints((uint64_t)out, capacity);
}

static std::set<std::string> results(XMountPoint *points, int count)
{
    assert(count >= 0);
    std::set<std::string> paths;
    for (int i = 0; i < count; ++i) assert(paths.insert(points[i].path).second);
    return paths;
}

int main()
{
    XMountPoint points[XMOUNT_MAX_POINTS]{};
    reset(); add(rootdir, "mnt");
    assert(query(points, 1) == 1 && !strcmp(points[0].path, "/"));
    assert(opens == 1 && closes == 1 && copies == 1 && !pins);

    reset();
    vfs_node_t mnt = add(rootdir, "mnt");
    add(mnt, "data", true);
    add(mnt, "unmounted");
    vfs_node_t media = add(rootdir, "media");
    vfs_node_t backup = add(media, "data", true);
    add(backup, "nested volume", true);
    add(rootdir, "proc", true);
    vfs_node_t secret = add(add(rootdir, "users"), "private", true);
    denied.insert(secret);
    gone.insert(add(rootdir, "gone", true));
    add(rootdir, "retired", true, file_dir | file_unlinked);
    add(rootdir, "deleted", true, file_dir | file_delete);
    add(rootdir, "alias", true, file_dir | file_symlink);
    int count = query(points);
    assert(results(points, count) == std::set<std::string>({"/", "/mnt/data", "/media/data",
                                                          "/media/data/nested volume", "/proc"}));
    assert(!pins && opens == closes && copies == 1);
    opens = closes = copies = 0;
    strcpy(points[0].path, "unchanged");
    assert(query(points, 1) == -ENOSPC && !opens && !copies && !strcmp(points[0].path, "unchanged"));

    reset(false); add(rootdir, "mnt");
    assert(query(points) == 0 && !copies && !opens);
    reset(false); add(rootdir, "tmp", true);
    assert(query(points) == 1 && !strcmp(points[0].path, "/tmp"));

    reset();
    assert(query(nullptr) == -EFAULT && !opens);
    assert(query(points, 0) == -EINVAL && !opens);
    assert(query(points, XMOUNT_MAX_POINTS + 1) == -EINVAL && !opens);
    no_pagedir = true;
    assert(query(points) == -EFAULT && !opens);
    no_pagedir = false; bad_copy = true;
    assert(query(points) == -EFAULT && !pins && closes == 1);
    bad_copy = false;
    assert(query((XMountPoint *)1) == -EFAULT && !pins);

    reset(); add(rootdir, std::string(XMOUNT_PATH_MAX, 'x'), true);
    assert(query(points) == -ENAMETOOLONG && !locked && !opens);
    reset();
    vfs_node_t parent = rootdir;
    for (unsigned i = 0; i < 132; ++i) parent = add(parent, "a");
    assert(query(points) == -ELOOP && !locked && !opens);
    reset();
    vfs_node_t file = add(rootdir, "file", false, 1);
    // A malformed or enormous cache must not keep the child lock forever.
    cells.clear(); rootdir->child = nullptr;
    for (unsigned i = 0; i < 65537; ++i)
    {
        cells.push_back({file, nullptr});
        if (i) cells[i - 1].next = &cells[i];
    }
    rootdir->child = &cells.front();
    assert(query(points) == -E2BIG && !locked && !opens);
    puts("mount_points: system root, nested mounts, duplicate names, empty /mnt, permissions, races and limits PASS");
}
