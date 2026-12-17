// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <block_access.h>

enum TaskStatus { RUNNING, DEATH, OUT };
struct Task
{
    uint64_t tid;
    unsigned ime_storage_depth;
    TaskStatus status = RUNNING;
} first{1, 0}, second{2, 0};
using tcb_t = Task *;
static tcb_t current = &first;
tcb_t get_current_task() { return current; }
bool scheduler_task_referenced(tcb_t) { return false; }
static unsigned host_lock_depth;
#include "block_access_host.inc"

using errno_t = int;
using spin_t = int;
static unsigned spins;
static void spin_lock(spin_t *) { ++spins; }
static void spin_unlock(spin_t *) { assert(spins); --spins; }
static spin_t RD_lk, WR_lk;
constexpr int EOK = 0, VFS_STATUS_FAILED = -1, VFS_STATUS_SUCCESS = 0;
constexpr unsigned file_none = 1, file_dir = 2, file_block = 4;
enum { DEVICE_BLOCK, DEVICE_STREAM, DEVICE_FB };
struct device_t
{
    int flag, type;
    size_t vdiskid, size;
    size_t (*read)(int, uint8_t *, size_t, size_t);
    size_t (*write)(int, uint8_t *, size_t, size_t);
    int (*ioctl)(device_t *, size_t, void *);
    int (*poll)(size_t);
    void *(*map)(int, void *, size_t);
} device_ctl[256];
struct device_handle { device_t *device; char *name; bool is_dir; };
using device_handle_t = device_handle *;
struct list { void *data; list *next, *prev; };
using list_t = list *;
struct vfs_node
{
    int fsid;
    unsigned type, refcount;
    void *handle;
    uint64_t size, rdev, dev, inode, createtime, readtime, writetime;
    vfs_node *parent, *root;
    list_t child;
    bool visited;
    char *name;
};
using vfs_node_t = vfs_node *;
static int devfs_id = 5;
static size_t backend_calls, flushes;
static bool flush_fails;
static size_t backend(int, uint8_t *, size_t bytes, size_t)
{
    assert(!spins && !host_lock_depth); ++backend_calls; return bytes;
}
static int backend_flush(device_t *, size_t, void *)
{
    assert(!spins && !host_lock_depth); ++flushes; return flush_fails ? -EIO : 0;
}
static void empty() {}
static void *backend_map(int, void *, size_t) { ++backend_calls; return reinterpret_cast<void *>(1); }
static size_t blk_device_read(int id, void *buffer, size_t offset, size_t size)
{
    BlockAccessIo access(id, 0, offset, size);
    return access.ready() ? backend(id, static_cast<uint8_t *>(buffer), size, offset) : size_t(-1);
}
static size_t blk_device_write(device_t device, const void *buffer, size_t offset, size_t size)
{
    BlockAccessIo access(device.vdiskid, 0, offset, size);
    return access.ready() ? backend(device.vdiskid, const_cast<uint8_t *>(static_cast<const uint8_t *>(buffer)),
                                    size, offset) : size_t(-1);
}
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#include "devfs_glue.inc"

static RegisteredDeviceHandle handles[4];
static vfs_node nodes[4];
static unsigned allocations;
static void *host_malloc(size_t size)
{
    assert(!spins && !host_lock_depth);
    void *memory = std::malloc(size);
    if (memory) ++allocations;
    return memory;
}
static void host_free(void *pointer)
{
    assert(!spins && !host_lock_depth);
    if (pointer) { assert(allocations); --allocations; }
    std::free(pointer);
}
static vfs_node_t vfs_open(const char *path)
{
    assert(!spins && !host_lock_depth);
    unsigned id = !std::strcmp(path, "/dev/a") ? 1 : !std::strcmp(path, "/dev/b") ? 2 : 0;
    ++nodes[id].refcount;
    return &nodes[id];
}
static int vfs_close(vfs_node_t node)
{
    assert(!spins && !host_lock_depth && node->refcount > 1); --node->refcount; return 0;
}
static void vfs_child_lock() { ++spins; }
static void vfs_child_unlock() { --spins; }
static bool is_virtual_fs(const char *path) { return !path || path[0] != '/'; }
static uint64_t realtime_ns() { return 1000000000; }
static bool fatfs_name_equal(const char *a, const char *b) { return !std::strcmp(a, b); }
static vfs_node_t vfs_child_append(vfs_node_t, const char *, void *) { assert(false); return nullptr; }
static unsigned ino;
struct FATFS {};
struct DIR {};
struct FIL {};
struct FILINFO { char fname[256]; unsigned fattrib; uint64_t fsize; };
using FRESULT = int;
constexpr int FR_OK = 0, FR_DISK_ERR = 1, FR_NOT_READY = 3, FR_NO_FILESYSTEM = 13;
constexpr unsigned AM_DIR = 0x10, FF_MAX_SS = 512, FM_FAT32 = 2, FM_SFD = 8;
struct MKFS_PARM { unsigned fmt, n_fat; };
typedef struct file { char *path; void *handle; bool is_dir; } *file_t;
static FATFS volume[10];
static int fatfs_id = 6;
static vfs_node_t drive_number_mapping[10];
static BlockAccessToken drive_leases[10];
static bool drive_prepared[10];
static unsigned fat_lock_depth;
static bool fatfs_poisoned;
#include "fat_gate_helpers.inc"
static void permissions_set_file_error(int) {}
static bool fatfs_lock() { if (fatfs_has_failed()) return false; ++fat_lock_depth; return true; }
static void fatfs_unlock() { assert(fat_lock_depth); --fat_lock_depth; }
constexpr unsigned IOBLKSYNC = 0x5461;
static int vfs_ioctl(vfs_node_t node, size_t command, void *value)
{
    return devfs_ioctl(node->handle, command, value);
}
static int alloc_number()
{
    for (int i = 0; i < 10; ++i) if (!drive_number_mapping[i]) return i;
    return -1;
}
static FRESULT mount_result, format_result;
static bool close_fails, unmount_fails;
static unsigned unmount_calls;
static BlockExtent extent(vfs_node_t node)
{
    BlockExtent result;
    assert(block_access_resolve_node(node, &result) == 0);
    return result;
}
static void mounted_io(const char *path)
{
    int drive = path[0] - '0';
    auto *node = drive_number_mapping[drive];
    assert(node && drive_leases[drive]);
    BlockAccessToken cannot_format;
    assert(block_access_claim(extent(node), true, &cannot_format) == -EBUSY);
    uint8_t buffer[512];
    assert(devfs_read(node->handle, buffer, 0, sizeof(buffer)) == sizeof(buffer));
}
static FRESULT f_mount(FATFS *, const char *path, int) { mounted_io(path); return mount_result; }
static FRESULT f_opendir(DIR *, const char *) { return FR_OK; }
static FRESULT f_readdir(DIR *, FILINFO *info) { info->fname[0] = 0; return FR_OK; }
static FRESULT f_closedir(DIR *) { return close_fails ? FR_DISK_ERR : FR_OK; }
static FRESULT f_close(FIL *) { assert(fat_lock_depth == 2); return FR_OK; }
static FRESULT f_unmount(const char *path)
{
    ++unmount_calls;
    int drive = path[0] - '0';
    assert(drive_number_mapping[drive] && drive_leases[drive]);
    assert(devfs_ioctl(drive_number_mapping[drive]->handle, 0x5461, nullptr) == 0);
    return unmount_fails ? FR_DISK_ERR : FR_OK;
}

using byte = uint8_t;
constexpr int RES_OK = 0, CTRL_SYNC = 0;
static uint8_t serial_sectors[10][7][512];
static bool get_identifier_random_bytes(void *out, size_t bytes)
{
    memset(out, 0x5a, bytes);
    return true;
}
static void initialize_serial(const char *path)
{
    unsigned drive = unsigned(path[0] - '0');
    auto *sector = serial_sectors[drive][0];
    memset(sector, 0, 512);
    sector[14] = 32; sector[50] = 6; sector[510] = 0x55; sector[511] = 0xaa;
    memcpy(sector + 82, "FAT32   ", 8);
    memcpy(serial_sectors[drive][6], sector, 512);
}
static int disk_read(byte drive, byte *out, uint64_t sector, unsigned count)
{
    assert(drive < 10 && (sector == 0 || sector == 6) && count == 1);
    memcpy(out, serial_sectors[drive][sector], 512);
    return RES_OK;
}
static int disk_write(byte drive, const byte *data, uint64_t sector, unsigned count)
{
    assert(drive < 10 && (sector == 0 || sector == 6) && count == 1);
    memcpy(serial_sectors[drive][sector], data, 512);
    return RES_OK;
}
static int disk_ioctl(byte, byte command, void *) { assert(command == CTRL_SYNC); return RES_OK; }

static FRESULT f_mkfs(const char *path, MKFS_PARM *, void *, size_t)
{
    initialize_serial(path);
    mounted_io(path);
    auto *node = drive_number_mapping[path[0] - '0'];
    current = &second;
    uint8_t buffer[512];
    size_t previous = backend_calls;
    assert(devfs_write(node->handle, buffer, 0, sizeof(buffer)) == size_t(-1));
    assert(backend_calls == previous);
    current = &first;
    return format_result;
}
static void fatfs_apply_filinfo(vfs_node_t, FILINFO *) {}
#define list_foreach(head, item) for (list_t item = (head); item; item = item->next)
#define malloc host_malloc
#define free host_free
#include "fat_glue.inc"
#undef malloc
#undef free

static void setup(bool flush_supported = true)
{
    assert(block_access_register_whole(0, 1024 * 1024, flush_supported) == 0);
    assert(block_access_publish_device(0, block_access_generation(0)) == 0);
    for (unsigned i = 1; i < 3; ++i)
    {
        assert(block_access_register_slice(i, 0, i * 131072, 65536) == 0);
        assert(block_access_publish_device(i, block_access_generation(i)) == 0);
    }
    for (unsigned i = 0; i < 3; ++i)
    {
        device_ctl[i] = {1, DEVICE_BLOCK, i, i ? 65536UL : 1024 * 1024UL,
                         backend, backend, backend_flush, nullptr, backend_map};
        handles[i].handle.device = &device_ctl[i];
        handles[i].generation = block_access_generation(i);
        nodes[i].fsid = devfs_id; nodes[i].type = file_block; nodes[i].refcount = 1;
        nodes[i].handle = &handles[i]; nodes[i].size = device_ctl[i].size;
    }
}

static void normal()
{
    vfs_node mount{}; mount.type = file_dir;
    assert(fatfs_mount("/dev/a", &mount) == 0);
    assert(nodes[1].refcount == 2);
    unsigned old_calls = backend_calls;
    vfs_node alias{}; alias.type = file_dir;
    assert(fatfs_mount("/dev/a", &alias) == -EBUSY && backend_calls == old_calls);
    auto *caller = vfs_open("/dev/b");
    assert(fatfs_format_node(caller) == 0); // Sibling remains writable while A is mounted.
    vfs_close(caller);
    assert(nodes[2].refcount == 1);
    BlockAccessToken lease;
    assert(block_access_claim(extent(&nodes[0]), true, &lease) == -EBUSY);
    assert(fatfs_prepare_unmount(mount.handle) == 0 && fat_lock_depth == 1);
    assert(drive_prepared[0]);
    auto *child = static_cast<file_t>(host_malloc(sizeof(struct file)));
    child->path = static_cast<char *>(host_malloc(4));
    std::strcpy(child->path, "0:x");
    child->handle = host_malloc(sizeof(FIL));
    child->is_dir = false;
    assert(fatfs_close(child) && fat_lock_depth == 1); // Actual cached close uses the prepared recursive lock.
    fatfs_unmount(mount.handle);
    assert(nodes[1].refcount == 1 && allocations == 0 && unmount_calls == 2);
    assert(block_access_claim(extent(&nodes[0]), true, &lease) == 0);
    assert(block_access_release(lease) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    setup(std::strcmp(argv[1], "unknown_flush") != 0);
    if (!std::strcmp(argv[1], "normal")) normal();
    else if (!std::strcmp(argv[1], "failed_format"))
    {
        format_result = FR_DISK_ERR;
        auto *caller = vfs_open("/dev/a");
        assert(fatfs_format_node(caller) == -EIO);
        assert(nodes[1].refcount == 3 && allocations == 1 && unmount_calls == 0);
        unsigned calls = backend_calls;
        assert(fatfs_format_node(caller) == -EIO && backend_calls == calls);
        vfs_close(caller);
        assert(nodes[1].refcount == 2); // Quarantined formatter still pins the device.
    }
    else if (!std::strcmp(argv[1], "failed_preflight"))
    {
        flush_fails = true;
        auto *caller = vfs_open("/dev/a");
        assert(fatfs_format_node(caller) == -EIO);
        assert(nodes[1].refcount == 3 && allocations == 1 && unmount_calls == 0);
        assert(flushes == 1 && backend_calls == 0);
        unsigned calls = flushes;
        assert(fatfs_format_node(caller) == -EIO && flushes == calls);
        vfs_close(caller);
    }
    else if (!std::strcmp(argv[1], "failed_mount"))
    {
        mount_result = FR_DISK_ERR;
        vfs_node mount{};
        assert(fatfs_mount("/dev/a", &mount) == -EIO);
        assert(nodes[1].refcount == 2 && allocations == 1 && unmount_calls == 0);
    }
    else if (!std::strcmp(argv[1], "no_filesystem"))
    {
        mount_result = FR_NO_FILESYSTEM;
        vfs_node mount{};
        assert(fatfs_mount("/dev/a", &mount) == -1);
        assert(nodes[1].refcount == 1 && allocations == 0);
        BlockAccessToken lease;
        assert(block_access_claim(extent(&nodes[1]), true, &lease) == 0);
        assert(block_access_release(lease) == 0);
    }
    else if (!std::strcmp(argv[1], "stale_devfs"))
    {
        assert(block_access_unregister(1) == 0);
        assert(block_access_register_slice(1, 0, 262144, 65536) == 0);
        assert(block_access_publish_device(1, block_access_generation(1)) == 0);
        uint8_t buffer[512];
        BlockExtent ignored;
        assert(block_access_resolve_node(&nodes[1], &ignored) == -ENODEV);
        assert(devfs_read(nodes[1].handle, buffer, 0, sizeof(buffer)) == size_t(-1));
        assert(devfs_write(nodes[1].handle, buffer, 0, sizeof(buffer)) == size_t(-1));
        assert(devfs_ioctl(nodes[1].handle, 0x5461, nullptr) == -ENODEV);
        assert(devfs_poll(nodes[1].handle, 1) == -ENODEV);
        assert(devfs_map(nodes[1].handle, nullptr, 0, 4096, 1, 0) == nullptr);
        assert(!backend_calls && !flushes);
    }
    else if (!std::strcmp(argv[1], "stream_to_block") || !std::strcmp(argv[1], "block_to_stream"))
    {
        if (!std::strcmp(argv[1], "stream_to_block")) handles[1].generation = 0;
        else device_ctl[1].type = DEVICE_STREAM;
        uint8_t buffer[512];
        BlockExtent ignored;
        assert(block_access_resolve_node(&nodes[1], &ignored) == -ENODEV);
        assert(devfs_read(nodes[1].handle, buffer, 0, sizeof(buffer)) == size_t(-1));
        assert(devfs_write(nodes[1].handle, buffer, 0, sizeof(buffer)) == size_t(-1));
        assert(devfs_ioctl(nodes[1].handle, 0x5461, nullptr) == -ENODEV);
        assert(devfs_poll(nodes[1].handle, 1) == -ENODEV);
        assert(devfs_map(nodes[1].handle, nullptr, 0, 4096, 1, 0) == nullptr);
        assert(!backend_calls && !flushes);
    }
    else if (!std::strcmp(argv[1], "unknown_flush"))
    {
        auto *caller = vfs_open("/dev/a");
        assert(fatfs_format_node(caller) == -EOPNOTSUPP);
        assert(!allocations && !backend_calls && !flushes);
        assert(caller->refcount == 2); vfs_close(caller);
        vfs_node mount{};
        assert(fatfs_mount("/dev/a", &mount) == 0);
        unsigned calls = backend_calls;
        assert(fatfs_prepare_unmount(mount.handle) == -EOPNOTSUPP);
        assert(!drive_prepared[0] && backend_calls == calls && flushes == 0);
        // The mounted tree/device/cache are retained after the failed gate.
        assert(nodes[1].refcount == 2);
    }
    else if (!std::strcmp(argv[1], "late_close_error") || !std::strcmp(argv[1], "late_unmount_error"))
    {
        vfs_node mount{};
        assert(fatfs_mount("/dev/a", &mount) == 0);
        assert(fatfs_prepare_unmount(mount.handle) == 0 && fat_lock_depth == 1);
        close_fails = !std::strcmp(argv[1], "late_close_error");
        unmount_fails = !close_fails;
        assert(fatfs_unmount_checked(mount.handle) == -EIO && fat_lock_depth == 0);
        assert(nodes[1].refcount == 2 && allocations == 3);
        assert(unmount_calls == (close_fails ? 0U : 1U));
        unsigned calls = backend_calls, saved_flushes = flushes;
        assert(fatfs_unmount_checked(mount.handle) == -EIO);
        assert(backend_calls == calls && flushes == saved_flushes && allocations == 3);
    }
    else assert(false);
    assert(!fat_lock_depth && !host_lock_depth && !spins);
    std::puts("actual devfs/FAT lease lifecycle passed");
}
