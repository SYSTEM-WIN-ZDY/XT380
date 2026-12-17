// SPDX-License-Identifier: Apache-2.0
// Actual VFS bodies with legacy properties and observable backend teardown.
#include "vfs_fixture.inc"
#include <algorithm>

// Actual FAT directory-cache logic with a bounded directory API seam. It still
// invokes the actual VFS retirement/close code, and backend closes assert that
// the FAT mutex has already been released.
struct FILINFO { char fname[64]; unsigned fattrib; uint64_t fsize; };
struct DIR { size_t index; };
struct file { const char *path; void *handle; bool is_dir; };
using file_t = file *;
using FRESULT = int;
constexpr int FR_OK = 0, FR_DISK_ERR = 1;
constexpr unsigned AM_DIR = 16;
static unsigned fat_lock_depth, fat_closed_dirs, fat_backend_closes;
static int fat_read_error_at = -1;
static uint64_t ino = 2;
static bool fatfs_lock() { assert(!held_locks); ++fat_lock_depth; return true; }
static void fatfs_unlock() { assert(fat_lock_depth); --fat_lock_depth; }
static bool fatfs_name_equal(const char *a, const char *b) { return !std::strcmp(a, b); }
static void fatfs_apply_filinfo(vfs_node_t node, const FILINFO *) { node->createtime = 123; }
static FRESULT f_stat(const char *, FILINFO *info) { *info = {}; info->fattrib = AM_DIR; return FR_OK; }
static FRESULT f_opendir(DIR *dir, const char *) { dir->index = 0; return FR_OK; }
static FRESULT f_readdir(DIR *dir, FILINFO *info)
{
    assert(fat_lock_depth);
    if (int(dir->index++) == fat_read_error_at) return FR_DISK_ERR;
    *info = {};
    return FR_OK;
}
static FRESULT f_closedir(DIR *) { ++fat_closed_dirs; return FR_OK; }
#define malloc checked_malloc
#define free checked_free
#define list_foreach(head, entry) for (list_t entry = (head); entry; entry = entry->next)
#include "fat_stat_production.inc"
#undef list_foreach
#undef malloc
#undef free

static int checked_error;
static unsigned checked_calls;
static void *checked_context;
static bool backend_lease_owned = true;
static int checked_teardown(void *context)
{
    assert(!held_locks);
    ++checked_calls;
    checked_context = context;
    if (!checked_error) backend_lease_owned = false;
    return checked_error ? -checked_error : 0;
}
static void legacy_fixture()
{
    fixture(false);
    vfs_set_readonly(1, false);
    vfs_set_managed_lifetime(1, false);
    vfs_set_unmount_quiescence(1, true);
    vfs_set_prepare_unmount(1, prepare_unmount);
    vfs_set_checked_unmount(1, checked_teardown);
    assert(!vfs_uses_managed_lifetime(mount_node));
    assert(fs_unmount_quiescence[1] && !readonly_unmounting[1]);
}
static vfs_node_t sibling()
{
    auto *other = child(rootdir, "other", file_dir);
    other->fsid = 1; // Both FAT volumes share one filesystem callback registry.
    other->root = other;
    other->is_mount = true;
    child(other, "file");
    return other;
}
static void unchanged(void *handle)
{
    assert(mount_node->is_mount && mount_node->fsid == 1 && mount_node->root == mount_node);
    assert(mount_node->handle == handle && !readonly_unmounting[1]);
}
static void busy()
{
    assert(vfs_unmount("/ro") == -1 && vfs_last_error() == EBUSY);
    assert(!preparations && !checked_calls && !unmounts && !readonly_unmounting[1]);
}
static void busy_refs()
{
    legacy_fixture();
    auto *descriptor_pin = vfs_open("/ro/file");
    assert(descriptor_pin);
    busy();
    vfs_close(descriptor_pin);
    // A cwd owns the same kind of retained vnode reference as this directory.
    auto *cwd_pin = vfs_open("/ro/dir");
    assert(cwd_pin);
    busy();
    vfs_close(cwd_pin);
    auto *nested = child(mount_node, "nested", file_dir);
    nested->is_mount = true;
    nested->root = nested;
    busy();
    nested->is_mount = false;
    nested->root = mount_node;
    assert(vfs_unmount("/ro") == 0 && preparations == 1 && checked_calls == 1);
    assert(!mount_node->is_mount && !mount_node->handle && !readonly_unmounting[1]);
    cleanup();
}
static void reset_barrier()
{
    std::lock_guard<std::mutex> lock(barrier_mutex);
    entered = released = false;
}
static void wait_barrier()
{
    std::unique_lock<std::mutex> lock(barrier_mutex);
    assert(barrier.wait_for(lock, std::chrono::seconds(5), [] { return entered; }));
}
static void release_barrier()
{
    std::lock_guard<std::mutex> lock(barrier_mutex);
    released = true;
    barrier.notify_all();
}
static void active_pathwalk()
{
    legacy_fixture();
    auto *other = sibling();
    block_lookup = true;
    stat_barrier_node = static_cast<vfs_node_t>(other->child->data);
    reset_barrier();
    std::thread reader([]
    {
        worker_lookup = true;
        auto *file = vfs_open("/other/file");
        assert(file);
        vfs_close(file);
    });
    wait_barrier();
    assert(path_traversals && !readonly_traversals[1]);
    busy(); // Unrelated active path traversal still pins the legacy cache walk.
    release_barrier();
    reader.join();
    block_lookup = false;
    assert(!path_traversals && vfs_unmount("/ro") == 0);
    cleanup();
}
static void prepare_failure()
{
    legacy_fixture();
    void *handle = mount_node->handle;
    list_t children = mount_node->child;
    int allocated = live_allocations;
    prepare_error = EIO;
    assert(vfs_unmount("/ro") == -EIO && vfs_last_error() == EIO);
    unchanged(handle);
    assert(mount_node->child == children && live_allocations == allocated && !checked_calls && !unmounts);
    auto *file = vfs_open("/ro/file");
    assert(file);
    vfs_close(file);
    prepare_error = 0;
    assert(vfs_unmount("/ro") == 0 && !readonly_unmounting[1]);
    cleanup();
}
static void late_failure()
{
    legacy_fixture();
    void *handle = mount_node->handle;
    checked_error = EIO;
    assert(vfs_unmount("/ro") == -EIO && vfs_last_error() == EIO);
    unchanged(handle);
    assert(checked_calls == 1 && checked_context == handle && !unmounts);
    assert(!mount_node->child && !mount_node->visited);
    auto *root = vfs_open("/ro");
    assert(root == mount_node);
    vfs_close(root);
    checked_error = 0;
    assert(vfs_unmount("/ro") == 0 && !mount_node->is_mount && !readonly_unmounting[1]);
    cleanup();
}
static void retirement()
{
    legacy_fixture();
    auto *other = sibling();
    block_prepare = true;
    reset_barrier();
    std::thread unmounting([] { assert(vfs_unmount("/ro") == 0); });
    wait_barrier();
    assert(readonly_unmounting[1] == mount_node);
    assert(!vfs_open("/ro/file") && !vfs_open("/ro"));
    unsigned before = mutations;
    assert(vfs_mkdir("/ro/no-create") == -1 && vfs_last_error() == EBUSY && mutations == before);
    auto *file = vfs_open("/other/file");
    assert(file && file->root == other && file->fsid == 1);
    char buffer[4];
    assert(vfs_read(file, buffer, 0, sizeof(buffer)) == 4 && !std::memcmp(buffer, "data", 4));
    vfs_close(file);
    release_barrier();
    unmounting.join();
    assert(!readonly_unmounting[1] && !mount_node->is_mount && !mount_node->handle && mount_node->fsid == 0);
    file = vfs_open("/other/file");
    assert(file && file->root == other && other->is_mount);
    vfs_close(file);
    cleanup();
}
static void legacy_symlink(bool desired_success)
{
    legacy_fixture();
    unsigned before = mutations;
    assert(!vfs_uses_managed_lifetime(mount_node));
    assert(vfs_symlink("/ro/virtual", "/ro/file") == 0);
    auto *link = vfs_open_no_follow("/ro/virtual");
    assert(link && (link->type & file_symlink) && link->linkname && !vfs_uses_managed_lifetime(link));
    // Legacy symlinks call the optional callback but retain their virtual
    // link even when that backend reports unsupported/error.
    assert(!std::strcmp(link->linkname, "/ro/file") && mutations == before + 1);
    vfs_close(link);
    auto *target = vfs_open("/ro/virtual");
    assert(target && target->type == file_none);
    vfs_close(target);
    assert(target->refcount == 2); // Tree plus legacy cache, no external opener.
    auto *outside_pin = desired_success ? nullptr : vfs_open("/ro/file");
    void *handle = mount_node->handle;
    list_t children = mount_node->child;
    int allocated = live_allocations;
    int result = vfs_unmount("/ro");
    if (desired_success)
        assert(result == 0 && !readonly_unmounting[1]); // Known expected failure.
    else
    {
        assert(result == -1 && vfs_last_error() == EBUSY);
        unchanged(handle);
        assert(mount_node->child == children && live_allocations == allocated && backend_lease_owned);
        assert(!preparations && !checked_calls && !unmounts);
        auto *again = vfs_open("/ro/virtual");
        char buffer[4];
        assert(again == target && vfs_read(again, buffer, 0, sizeof(buffer)) == 4);
        assert(!std::memcmp(buffer, "data", 4) && !vfs_uses_managed_lifetime(again));
        vfs_close(again);
        assert(target->refcount == 3); // Tree, independent outside pin and rebuilt cache.
        vfs_close(outside_pin);
    }
    cleanup();
}

static void lazy_reference()
{
    legacy_fixture();
    assert(vfs_symlink("/ro/lazy", "/ro/later") == 0);
    auto *link = vfs_open_no_follow("/ro/lazy");
    assert(link && !link->linkto);
    vfs_close(link);
    auto *target = child(mount_node, "later");
    auto *first = vfs_open("/ro/lazy");
    assert(first == target && link->linkto == target);
    // The directory owns one reference, the cache owns a different one,
    // and the open caller must own a third. This fails on the current code.
    assert(target->refcount == 3);
    vfs_close(first);
    assert(target->refcount == 2);
    auto *second = vfs_open("/ro/lazy");
    assert(second == target && target->refcount == 3);
    vfs_close(second);
    assert(target->refcount == 2);
    cleanup();
}

static std::mutex publication_lock;
static std::condition_variable publication_barrier;
static unsigned publication_arrivals;
static bool publication_release;
static vfs_node_t publication_target;
static errno_t publication_stat(void *, vfs_node_t node)
{
    assert(!held_locks);
    if (node == publication_target)
    {
        std::unique_lock<std::mutex> lock(publication_lock);
        ++publication_arrivals;
        publication_barrier.notify_all();
        publication_barrier.wait(lock, [] { return publication_release; });
    }
    return 0;
}

static void lazy_concurrent()
{
    legacy_fixture();
    assert(vfs_symlink("/ro/lazy", "/ro/later") == 0);
    auto *link = vfs_open_no_follow("/ro/lazy");
    assert(link && !link->linkto);
    vfs_close(link);
    publication_target = child(mount_node, "later");
    vfs_callback callbacks = *fs_callbacks[1];
    callbacks.stat = publication_stat;
    fs_callbacks[1] = &callbacks;
    vfs_node_t callers[2] = {};
    std::thread first([&] { callers[0] = vfs_open("/ro/lazy"); });
    std::thread second([&] { callers[1] = vfs_open("/ro/lazy"); });
    {
        std::unique_lock<std::mutex> lock(publication_lock);
        assert(publication_barrier.wait_for(lock, std::chrono::seconds(5), [] { return publication_arrivals == 2; }));
        publication_release = true;
        publication_barrier.notify_all();
    }
    first.join(); second.join();
    assert(callers[0] == publication_target && callers[1] == publication_target && link->linkto == publication_target);
    // Exactly one cache publication wins; neither racing caller donates its
    // own reference to that cache, or drops the other publisher's ownership.
    assert(publication_target->refcount == 4);
    vfs_close(callers[0]); vfs_close(callers[1]);
    assert(publication_target->refcount == 2);
    cleanup();
}

static void cached_target_free()
{
    legacy_fixture();
    assert(vfs_symlink("/outside-cache", "/ro/dir/leaf") == 0);
    auto *source = vfs_open_no_follow("/outside-cache");
    assert(source && source->linkto && source->linkto->refcount == 2);
    vfs_close(source);
    auto *directory = vfs_open("/ro/dir");
    assert(directory);
    vfs_close(directory);
    // Match FAT stat's actual prune sequence: the unvisited parent has no
    // outside reference, but a descendant is owned by a cache elsewhere.
    // Removal and vfs_free are deliberately separated, with no spin held.
    list_t removed = nullptr;
    vfs_child_lock();
    for (list_t entry = mount_node->child; entry; entry = entry->next)
        if (entry->data == directory)
        {
            removed = entry;
            if (entry->prev) entry->prev->next = entry->next;
            else mount_node->child = entry->next;
            if (entry->next) entry->next->prev = entry->prev;
            break;
        }
    vfs_child_unlock();
    assert(removed);
    checked_free(removed);
    vfs_free(directory);
    assert(vfs_last_error() == EBUSY); // The void private disposer retains busy storage.
    unsigned mount_pins = mount_node->refcount;
    vfs_free(directory);
    assert(mount_node->refcount == mount_pins); // A repeated compatibility call does not duplicate its pin.
    assert(vfs_unmount("/ro") == -1 && vfs_last_error() == EBUSY);
    assert(mount_node->is_mount && backend_lease_owned && !preparations && !checked_calls);
    // Current vfs_free ignores the descendant's cache-owned pin and frees
    // it. Following the still-live outside symlink is an actual ASan UAF.
    auto *again = vfs_open("/outside-cache");
    assert(again);
    vfs_close(again);
    assert(release_cached_links(rootdir) == 0);
    assert(vfs_try_free_detached(directory) == 0); // Drop the mount pin only after final storage cleanup.
    assert(vfs_unmount("/ro") == 0 && !backend_lease_owned);
    cleanup();
}

static int backend_error;
static vfs_node_t backend_error_node;
static int checked_backend_close(void *, vfs_node_t node)
{
    assert(!held_locks && !fat_lock_depth);
    ++fat_backend_closes;
    return node == backend_error_node ? -backend_error : 0;
}

static void checked_prune()
{
    legacy_fixture();
    assert(vfs_symlink("/outside-cache", "/ro/dir/leaf") == 0);
    auto *directory = vfs_child_find(mount_node, "dir");
    auto *target = vfs_child_find(directory, "leaf");
    assert(vfs_prune_child(mount_node, directory, 0, false) == -EBUSY);
    assert(vfs_child_find(mount_node, "dir") == directory && target->refcount == 2);
    auto *outside = vfs_open_no_follow("/outside-cache");
    assert(vfs_delete_owned(outside) == 0);
    assert(target->refcount == 1);
    vfs_set_finalize_node(1, checked_backend_close);
    assert(vfs_prune_child(mount_node, directory, 0, false) == 0);
    assert(!vfs_child_find(mount_node, "dir") && fat_backend_closes == 2);
    cleanup();
}

static void prune_close_error()
{
    legacy_fixture();
    auto *directory = vfs_child_find(mount_node, "dir");
    auto *leaf = vfs_child_find(directory, "leaf");
    backend_error_node = leaf;
    backend_error = EIO;
    vfs_set_finalize_node(1, checked_backend_close);
    int allocated = live_allocations;
    assert(vfs_prune_child(mount_node, directory, 0, false) == -EIO && vfs_last_error() == EIO);
    assert(vfs_child_find(mount_node, "dir") == directory && directory->child->data == leaf);
    assert(leaf->handle == nullptr && !leaf->visited && directory->refcount == 1);
    assert(live_allocations == allocated && !preparations && !checked_calls && backend_lease_owned);
    assert(fat_backend_closes == 1); // First close failure stops the whole walk.
    // A still-healthy backend can reopen a consumed cache handle. Real FAT
    // I/O errors instead poison the adapter and retain its failed storage.
    backend_error = 0;
    auto *again = vfs_open("/ro/dir/leaf");
    assert(again == leaf && leaf->handle == leaf);
    vfs_close(again);
    assert(vfs_prune_child(mount_node, directory, 0, false) == 0);
    cleanup();
}

static void cross_cache_error()
{
    legacy_fixture();
    auto *other = child(rootdir, "other", file_dir);
    other->fsid = 2;
    other->root = other;
    other->is_mount = true;
    fs_callbacks[2] = fs_callbacks[1];
    vfs_set_managed_lifetime(2, true);
    vfs_set_unlinked_lifetime(2, true);
    auto *victim = child(other, "victim");
    assert(vfs_symlink("/ro/cache", "/other/victim") == 0);
    auto *source = vfs_child_find(mount_node, "cache");
    auto *opened = vfs_open("/other/victim");
    erase_error = 0;
    assert(vfs_delete_owned(opened) == 0 && victim->refcount == 1 && source->linkto == victim);
    backend_error_node = victim;
    backend_error = EIO;
    vfs_set_finalize_node(2, checked_backend_close);
    void *handle = mount_node->handle;
    list_t children = mount_node->child;
    assert(vfs_unmount("/ro") == -EIO && vfs_last_error() == EIO);
    unchanged(handle);
    assert(mount_node->child == children && source->linkto == nullptr);
    assert(!preparations && !checked_calls && backend_lease_owned && fat_backend_closes == 1);
    // The failed target's cache reference was consumed exactly once. Releasing
    // the independent source mount does not retry or close that victim again.
    assert(vfs_unmount("/ro") == 0 && fat_backend_closes == 1);
    vfs_set_finalize_node(2, nullptr);
    cleanup();
}

static void cache_overflow()
{
    legacy_fixture();
    assert(vfs_symlink("/ro/lazy", "/ro/later") == 0);
    auto *source = vfs_child_find(mount_node, "lazy");
    auto *target = child(mount_node, "later");
    target->refcount = uint32_t(-1) - 1;
    auto *caller = vfs_open("/ro/lazy");
    assert(caller == target && target->refcount == uint32_t(-1) && !source->linkto);
    vfs_close(caller);
    assert(target->refcount == uint32_t(-1) - 1);
    target->refcount = 1;
    caller = vfs_open("/ro/lazy");
    vfs_close(caller);
    assert(source->linkto == target && target->refcount == 2);
    target->refcount = uint32_t(-1);
    assert(!vfs_open("/ro/lazy") && vfs_last_error() == EOVERFLOW);
    assert(target->refcount == uint32_t(-1) && source->refcount == 1);
    target->refcount = 2;
    cleanup();
}

static void fat_scan_retirement()
{
    legacy_fixture();
    assert(vfs_symlink("/outside-cache", "/ro/dir/leaf") == 0);
    auto *directory = vfs_child_find(mount_node, "dir");
    vfs_set_finalize_node(1, checked_backend_close);
    file context{"0:/", nullptr, true};
    assert(fatfs_stat(&context, mount_node) == 0);
    assert(!fat_lock_depth && fat_closed_dirs == 1);
    assert(vfs_child_find(mount_node, "dir") == directory); // Descendant cache pin keeps its parent too.
    auto *leaf = vfs_open("/outside-cache");
    assert(leaf && leaf->refcount >= 3);
    vfs_close(leaf);
    auto *outside = vfs_open_no_follow("/outside-cache");
    assert(vfs_delete_owned(outside) == 0);
    assert(fatfs_stat(&context, mount_node) == 0);
    assert(!vfs_child_find(mount_node, "dir") && !fat_lock_depth && fat_closed_dirs == 2);
    cleanup();
}

static void fat_scan_error()
{
    legacy_fixture();
    auto *directory = vfs_child_find(mount_node, "dir");
    list_t original = mount_node->child;
    vfs_set_finalize_node(1, checked_backend_close);
    fat_read_error_at = 0;
    file context{"0:/", nullptr, true};
    assert(fatfs_stat(&context, mount_node) == -EIO);
    assert(!fat_lock_depth && mount_node->child == original && vfs_child_find(mount_node, "dir") == directory);
    assert(!fat_backend_closes); // Partial scans never prove missing names.
    fat_read_error_at = -1;
    cleanup();
}

static void detached_capacity()
{
    legacy_fixture();
    vfs_node_t retained[65] = {};
    for (auto &node : retained)
    {
        node = vfs_node_alloc(nullptr, "detached");
        assert(node);
        node->parent = mount_node;
        node->root = mount_node;
        node->fsid = 1;
        node->refcount = 2; // One tree owner and one simulated outside opener.
        vfs_free(node);
        assert(vfs_last_error() == EBUSY);
    }
    assert(detached_retention_overflow && mount_node->refcount == 65);
    assert(vfs_unmount("/ro") == -1 && vfs_last_error() == EBUSY && !preparations && backend_lease_owned);
    for (auto *node : retained)
    {
        node->refcount = 1; // Explicitly release the synthetic opener.
        assert(vfs_try_free_detached(node) == 0);
    }
    assert(mount_node->refcount == 1 && detached_retention_overflow);
    // Exhaustion remains fail-closed until a simulated machine reset.
    assert(vfs_unmount("/ro") == -1 && vfs_last_error() == EBUSY);
    detached_retention_overflow = false;
    cleanup();
}

static std::string make_long_directory(size_t length, char tag, vfs_node_t &last)
{
    std::string path;
    size_t remaining = length - 1;
    last = rootdir;
    while (remaining)
    {
        size_t width = remaining > 255 ? std::min(size_t(255), remaining - 2) : remaining;
        std::string component(width, tag);
        last = child(last, component.c_str(), file_dir);
        path += "/" + component;
        remaining -= width;
        if (remaining) --remaining;
    }
    assert(path.size() == length);
    return path;
}

static void long_links()
{
    legacy_fixture();
    for (size_t length : {size_t(255), size_t(256), size_t(300), size_t(4095)})
    {
        vfs_node_t destination;
        auto path = make_long_directory(length, char('a' + length % 20), destination);
        std::string alias = "/ro/long" + std::to_string(length);
        assert(vfs_symlink(alias.c_str(), path.c_str()) == 0);
        auto *source = vfs_child_find(mount_node, alias.c_str() + 4);
        assert(source && release_cached_links(source) == 0 && !source->linkto);
        auto *opened = vfs_open(alias.c_str());
        assert(opened == destination && opened->refcount == 3);
        vfs_close(opened);
        assert(destination->refcount == 2 && source->linkto == destination);
        if (length == 4095)
        {
            child(destination, "x");
            auto expanded = alias + "/x";
            assert(!vfs_open(expanded.c_str()) && vfs_last_error() == ENAMETOOLONG);
            assert(destination->refcount == 2 && source->refcount == 1);
            assert(release_cached_links(source) == 0);
            assert(!vfs_open(expanded.c_str()) && vfs_last_error() == ENAMETOOLONG);
            assert(destination->refcount == 1 && source->refcount == 1);
            std::string too_long = path + "z"; // Its 4095-byte prefix is a real directory.
            assert(vfs_symlink("/ro/too-long", too_long.c_str()) == 0);
            assert(!vfs_open("/ro/too-long") && vfs_last_error() == ENAMETOOLONG);
            assert(destination->refcount == 1);
        }
        if (length == 300)
        {
            std::string relative = "../" + path.substr(1);
            assert(vfs_symlink("/ro/relative-long", relative.c_str()) == 0);
            opened = vfs_open("/ro/relative-long");
            assert(opened == destination);
            vfs_close(opened);
            assert(release_cached_links(vfs_child_find(mount_node, "relative-long")) == 0);
            for (int allocation = 0; allocation < 8; ++allocation)
            {
                assert(release_cached_links(source) == 0);
                int baseline = live_allocations;
                fail_allocation = allocation;
                opened = vfs_open(alias.c_str());
                fail_allocation = -1;
                if (opened) vfs_close(opened);
                assert(release_cached_links(source) == 0);
                assert(destination->refcount == 1 && source->refcount == 1 && live_allocations == baseline);
            }
        }
    }
    cleanup();
}
// These pauses are in the host platform lock/allocation/free seams. They do
// not change production path resolution or publication bodies.
static thread_local bool capture_worker, relative_capture_worker, pause_next_lock, rename_worker;
static vfs_node_t capture_source;
static uintptr_t retired_name;
static void parent_lock_pause()
{
    if (pause_next_lock)
    {
        pause_next_lock = false;
        pause_at_barrier();
    }
}

static void relative_allocation_pause(size_t size)
{
    if (relative_capture_worker && size == VFS_LINK_PATH_MAX + 1) pause_next_lock = true;
}

static errno_t capture_stat(void *, vfs_node_t node)
{
    if (capture_worker && node == capture_source) pause_next_lock = true;
    return 0;
}

static void name_free_pause(uintptr_t address)
{
    if (rename_worker && address == retired_name) pause_at_barrier();
}

static void move_existing_child(vfs_node_t source, vfs_node_t destination)
{
    // The namespace publication performed by native rename: move the existing
    // list cell and parent pointer atomically, without allocations or callbacks.
    vfs_child_lock();
    auto *parent = source->parent;
    auto *entry = parent->child;
    while (entry && entry->data != source) entry = entry->next;
    assert(entry);
    if (entry->prev) entry->prev->next = entry->next;
    else parent->child = entry->next;
    if (entry->next) entry->next->prev = entry->prev;
    entry->prev = nullptr;
    entry->next = destination->child;
    if (entry->next) entry->next->prev = entry;
    destination->child = entry;
    source->parent = destination;
    vfs_child_unlock();
}

static void parent_capture(bool relative)
{
    legacy_fixture();
    auto *old_parent = child(mount_node, "old", file_dir);
    auto *new_parent = child(mount_node, "new", file_dir);
    auto *destination = relative ? child(new_parent, "item") : new_parent;
    capture_source = child(old_parent, relative ? "link" : "child", relative ? file_symlink : file_dir);
    if (relative) capture_source->linkname = checked_strdup("item");
    vfs_callback callbacks = *fs_callbacks[1];
    callbacks.stat = capture_stat;
    fs_callbacks[1] = &callbacks;
    before_child_lock_seam = parent_lock_pause;
    allocation_seam = relative_allocation_pause;
    reset_barrier();
    vfs_node_t result = nullptr;
    std::thread reader([&]
    {
        capture_worker = true;
        relative_capture_worker = relative;
        result = vfs_open(relative ? "/ro/old/link" : "/ro/old/child/..");
    });
    wait_barrier();
    if (relative)
    {
        auto *source = vfs_open_no_follow("/ro/old/link");
        assert(source == capture_source && vfs_rename(source, "/ro/new/link") == 0);
        vfs_close(source);
    }
    else move_existing_child(capture_source, new_parent);
    auto *removed = vfs_open("/ro/old");
    assert(removed == old_parent);
    erase_error = 0;
    assert(vfs_delete_owned(removed) == 0 && !vfs_child_find(mount_node, "old"));
    // The old parent is now actually freed by production finalization. The
    // reader must acquire the new parent after the paused lock boundary.
    release_barrier();
    reader.join();
    assert(result == destination);
    vfs_close(result);
    assert(new_parent->refcount == 1);
    if (relative) assert(!capture_source->linkto && destination->refcount == 1);
    before_child_lock_seam = nullptr;
    allocation_seam = nullptr;
    cleanup();
}

static void rename_relative()
{
    legacy_fixture();
    auto *old_parent = child(mount_node, "old", file_dir);
    auto *new_parent = child(mount_node, "new", file_dir);
    auto *old_target = child(old_parent, "item");
    auto *new_target = child(new_parent, "item");
    assert(vfs_symlink("/ro/old/link", "item") == 0);
    auto *source = vfs_open_no_follow("/ro/old/link");
    auto *cell = old_parent->child;
    while (cell->data != source) cell = cell->next;
    // Model an existing cache's owned reference. Rename must evict it before
    // moving relative text to a different parent, then resolve the new target.
    vfs_child_lock();
    source->linkto = old_target;
    ++old_target->refcount;
    vfs_child_unlock();
    int allocations = live_allocations;
    assert(vfs_rename(source, "/ro/new/moved") == 0);
    assert(source->parent == new_parent && !std::strcmp(source->name, "moved") && !source->linkto);
    assert(new_parent->child == cell && old_target->refcount == 1);
    assert(old_parent->refcount == 1 && new_parent->refcount == 1 && live_allocations == allocations);
    auto *opened = vfs_open("/ro/new/moved");
    assert(opened == new_target && !source->linkto);
    vfs_close(opened);
    assert(vfs_rename(source, "/ro/new/again") == 0 && new_parent->refcount == 1);
    assert(vfs_rename(source, "last") == 0 && new_parent->refcount == 1);
    child(new_parent, "taken");
    assert(vfs_rename(source, "/ro/new/taken") == -EEXIST && vfs_last_error() == EEXIST);
    assert(!std::strcmp(source->name, "last") && source->parent == new_parent);
    auto *other = sibling();
    assert(vfs_rename(source, "/other/cross") == -EXDEV && vfs_last_error() == EXDEV);
    assert(source->parent == new_parent && other->refcount == 1 && new_parent->refcount == 1);
    fail_allocation = 0;
    assert(vfs_rename(source, "/ro/new/oom") == -ENOMEM && vfs_last_error() == ENOMEM);
    fail_allocation = -1;
    assert(source->parent == new_parent && !std::strcmp(source->name, "last"));
    vfs_close(source);
    cleanup();
}

static void rename_cache_error()
{
    legacy_fixture();
    auto *old_parent = child(mount_node, "old", file_dir);
    auto *new_parent = child(mount_node, "new", file_dir);
    auto *other = child(rootdir, "other", file_dir);
    other->fsid = 2;
    other->root = other;
    other->is_mount = true;
    fs_callbacks[2] = fs_callbacks[1];
    vfs_set_managed_lifetime(2, true);
    vfs_set_unlinked_lifetime(2, true);
    auto *victim = child(other, "victim");
    assert(vfs_symlink("/ro/old/cache", "/other/victim") == 0);
    auto *source = vfs_open_no_follow("/ro/old/cache");
    erase_error = 0;
    assert(vfs_delete_owned(vfs_open("/other/victim")) == 0 && victim->refcount == 1);
    backend_error_node = victim;
    backend_error = EIO;
    vfs_set_finalize_node(2, checked_backend_close);
    assert(vfs_rename(source, "/ro/new/after") == -EIO && vfs_last_error() == EIO);
    assert(source->parent == old_parent && !std::strcmp(source->name, "cache") && !source->linkto);
    assert(old_parent->refcount == 1 && new_parent->refcount == 1 && fat_backend_closes == 1);
    for (auto *retiring : retiring_subtrees) assert(!retiring);
    assert(vfs_rename(source, "/ro/new/after") == 0 && fat_backend_closes == 1);
    vfs_close(source);
    vfs_set_finalize_node(2, nullptr);
    cleanup();
}

static void rename_name_publication()
{
    legacy_fixture();
    assert(vfs_symlink("/ro/before", "/ro/file") == 0);
    auto *source = vfs_open_no_follow("/ro/before");
    retired_name = reinterpret_cast<uintptr_t>(source->name);
    after_free_seam = name_free_pause;
    reset_barrier();
    int result = -1;
    std::thread writer([&]
    {
        rename_worker = true;
        result = vfs_rename(source, "/ro/after");
    });
    wait_barrier();
    // The old name has actually been freed while the writer is paused outside
    // the lock. A concurrent actual fullpath snapshot must see the new name.
    char *path = vfs_get_fullpath(source);
    assert(path && !std::strcmp(path, "/ro/after"));
    checked_free(path);
    release_barrier();
    writer.join();
    assert(result == 0 && mount_node->refcount == 1);
    after_free_seam = nullptr;
    vfs_close(source);
    cleanup();
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const std::string scenario = argv[1];
    if (scenario == "busy_refs") busy_refs();
    else if (scenario == "active_pathwalk") active_pathwalk();
    else if (scenario == "prepare_failure") prepare_failure();
    else if (scenario == "late_failure") late_failure();
    else if (scenario == "retirement") retirement();
    else if (scenario == "legacy_symlink") legacy_symlink(true);
    else if (scenario == "legacy_symlink_busy") legacy_symlink(false);
    else if (scenario == "lazy_reference") lazy_reference();
    else if (scenario == "lazy_concurrent") lazy_concurrent();
    else if (scenario == "cached_target_free") cached_target_free();
    else if (scenario == "checked_prune") checked_prune();
    else if (scenario == "prune_close_error") prune_close_error();
    else if (scenario == "cross_cache_error") cross_cache_error();
    else if (scenario == "cache_overflow") cache_overflow();
    else if (scenario == "fat_scan_retirement") fat_scan_retirement();
    else if (scenario == "fat_scan_error") fat_scan_error();
    else if (scenario == "detached_capacity") detached_capacity();
    else if (scenario == "long_links") long_links();
    else if (scenario == "parent_dotdot") parent_capture(false);
    else if (scenario == "parent_relative") parent_capture(true);
    else if (scenario == "rename_relative") rename_relative();
    else if (scenario == "rename_cache_error") rename_cache_error();
    else if (scenario == "rename_name_publication") rename_name_publication();
    else std::abort();
    assert(!held_locks && !path_traversals && live_allocations == 0);
    std::printf("PASS actual legacy VFS unmount: %s\n", scenario.c_str());
}
