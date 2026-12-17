// SPDX-License-Identifier: Apache-2.0
// Actual FAT locking, exit and lifetime functions with host VFS/FatFs backends.
#include <block_access.h>
#include <mutex.h>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

static thread_local tcb_t current;
static thread_local unsigned host_lock_depth, spin_depth;
static std::mutex metadata_lock;
static std::atomic<unsigned> yields{0};
static thread_control_block caller, reaper, waiter;
tcb_t get_current_task() { return current; }
bool scheduler_task_referenced(tcb_t task) { return task->referenced.load(std::memory_order_acquire); }
void scheduler_yield() { assert(!host_lock_depth && !spin_depth); ++yields; std::this_thread::yield(); }
void test_relax() { std::this_thread::yield(); }
void spin_lock(spin_t *) { metadata_lock.lock(); ++spin_depth; }
void spin_unlock(spin_t *) { assert(spin_depth == 1); --spin_depth; metadata_lock.unlock(); }
#include "block_access_host.inc"

using errno_t = int;
using u32 = uint32_t;
constexpr int EOK = 0, VFS_STATUS_SUCCESS = 0, VFS_STATUS_FAILED = -1;
constexpr unsigned file_none = 1, file_dir = 2, file_block = 4;
constexpr size_t IOBLKSYNC = 0x5461;
constexpr unsigned AM_DIR = 0x10, FF_MAX_SS = 512, FM_FAT32 = 2, FM_SFD = 8;
struct list { void *data; list *next, *prev; };
using list_t = list *;
struct vfs_node
{
    int fsid = 5;
    unsigned type = file_block, refcount = 1;
    void *handle = nullptr;
    uint64_t size = 65536, rdev = 0, dev = 0, inode = 0, createtime = 0, readtime = 0, writetime = 0;
    vfs_node *parent = nullptr, *root = nullptr;
    list_t child = nullptr;
    bool visited = false;
    char *name = nullptr;
    unsigned id = 0;
    uint64_t generation = 0;
};
using vfs_node_t = vfs_node *;
struct statfs {};
struct FATFS {};
struct DIR {};
struct FILINFO { char fname[256]; unsigned fattrib; uint64_t fsize; };
using FRESULT = int;
constexpr int FR_OK = 0, FR_DISK_ERR = 1, FR_NOT_READY = 3;
struct MKFS_PARM { unsigned fmt, n_fat; };
typedef struct file { char *path; void *handle; bool is_dir; } *file_t;
static FATFS volume[10];
static int fatfs_id = 6;
static vfs_node_t drive_number_mapping[10];
static BlockAccessToken drive_leases[10];
static bool drive_prepared[10];
static unsigned ino, past_guard;
static unsigned reads, writes, flushes, opens, closes, frees, mkfs_calls, unmounts;
static unsigned abandon_backend;
static bool flush_error;
static bool close_error, unmount_error;
static thread_local int last_error;
static std::unordered_map<void *, size_t> allocations;
static vfs_node backend_nodes[3];

void permissions_set_file_error(int error) { last_error = error; }
static void *host_malloc(size_t size)
{
    assert(!spin_depth && !host_lock_depth);
    void *memory = std::malloc(size);
    assert(memory && allocations.emplace(memory, size).second);
    return memory;
}
static void host_free(void *memory)
{
    assert(!spin_depth && !host_lock_depth);
    if (memory) { assert(allocations.erase(memory) == 1); ++frees; }
    std::free(memory);
}
static vfs_node_t vfs_open(const char *path)
{
    assert(!spin_depth && !host_lock_depth);
    ++opens;
    unsigned id = std::strcmp(path, "/dev/a") ? 2 : 1;
    ++backend_nodes[id].refcount;
    return &backend_nodes[id];
}
static int vfs_close(vfs_node_t node)
{
    assert(!spin_depth && !host_lock_depth && node->refcount > 1);
    --node->refcount;
    ++closes;
    return 0;
}
static void vfs_child_lock() { ++spin_depth; }
static void vfs_child_unlock() { assert(spin_depth); --spin_depth; }
static bool is_virtual_fs(const char *path) { return !path || path[0] != '/'; }
static uint64_t realtime_ns() { return 1000000000ULL; }
static bool fatfs_name_equal(const char *a, const char *b) { return !std::strcmp(a, b); }
static vfs_node_t vfs_child_append(vfs_node_t, const char *, void *) { std::abort(); }
static void fatfs_apply_filinfo(vfs_node_t, FILINFO *) {}
int block_access_resolve_node(vfs_node_t node, BlockExtent *extent)
{
    return block_access_resolve(node->id, node->generation, extent);
}
static BlockExtent extent(unsigned id)
{
    BlockExtent result;
    assert(block_access_resolve(id, backend_nodes[id].generation, &result) == 0);
    return result;
}
static unsigned requests() { return reads + writes + flushes; }

[[noreturn]] static void discard_host_thread()
{
    // Forced OS removal omits C++/FAT unlock cleanup. Linux SYS_exit affects
    // only this thread; join precedes the scheduler-quiescence exit hooks.
    syscall(SYS_exit, 0);
    std::abort();
}

static int vfs_ioctl(vfs_node_t node, size_t request, void *)
{
    assert(!spin_depth && !host_lock_depth && request == IOBLKSYNC);
    if (abandon_backend == 1) discard_host_thread();
    BlockAccessToken ticket;
    assert(block_access_flush_begin(node->id, node->generation, &ticket) == 0);
    ++flushes;
    block_access_io_end(ticket);
    return flush_error ? -EIO : 0;
}
static FRESULT f_mount(FATFS *, const char *path, int)
{
    assert(!spin_depth && !host_lock_depth && current->ime_storage_depth);
    unsigned drive = unsigned(path[0] - '0');
    auto *node = drive_number_mapping[drive];
    assert(node && drive_leases[drive]);
    BlockAccessToken ticket;
    assert(block_access_io_begin(node->id, node->generation, 0, 512, &ticket) == 0);
    ++reads;
    block_access_io_end(ticket);
    return FR_OK;
}
static FRESULT f_opendir(DIR *, const char *) { return FR_OK; }
static FRESULT f_readdir(DIR *, FILINFO *info) { info->fname[0] = 0; return FR_OK; }
struct FIL {};
static void observe_cached_close();
static FRESULT f_close(FIL *)
{
    observe_cached_close();
    return FR_OK;
}
static FRESULT f_closedir(DIR *) { return close_error ? FR_DISK_ERR : FR_OK; }
static FRESULT f_unmount(const char *path)
{
    assert(!spin_depth && !host_lock_depth);
    ++unmounts;
    unsigned drive = unsigned(path[0] - '0');
    auto *node = drive_number_mapping[drive];
    assert(node && drive_leases[drive]);
    return unmount_error || vfs_ioctl(node, IOBLKSYNC, nullptr) ? FR_DISK_ERR : FR_OK;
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

static FRESULT f_mkfs(const char *path, MKFS_PARM *, void *work, size_t bytes)
{
    initialize_serial(path);
    assert(!spin_depth && !host_lock_depth && current->ime_storage_depth && work && bytes == FF_MAX_SS);
    ++mkfs_calls;
    auto *node = drive_number_mapping[path[0] - '0'];
    assert(node && node->refcount == 2 && drive_leases[path[0] - '0'] && allocations.count(work));
    BlockAccessToken ticket;
    assert(block_access_io_begin(node->id, node->generation, 0, bytes, &ticket) == 0);
    ++writes;
    if (abandon_backend == 2) discard_host_thread();
    block_access_io_end(ticket);
    return FR_OK;
}
static int alloc_number()
{
    for (int index = 0; index < 10; ++index) if (!drive_number_mapping[index]) return index;
    return -1;
}

#define list_foreach(head, item) for (list_t item = (head); item; item = item->next)
#define malloc host_malloc
#define free host_free
#include "fat_guard.inc"
#include "fat_init.inc"
#include "fat_full_callbacks.inc"
#include "fat_callback_gates.inc"
#undef malloc
#undef free

static void observe_cached_close()
{
    assert(fatfs_operate_lock.rcc == 2 && fatfs_depth == 2 && current->ime_storage_depth == 2);
}

static void setup(bool flush_supported = true)
{
    current = &caller;
    caller.tid = 1001;
    reaper.tid = 1002;
    waiter.tid = 1003;
    fatfs_init();
    assert(block_access_register_whole(0, 1024 * 1024, flush_supported) == 0);
    assert(block_access_publish_device(0, block_access_generation(0)) == 0);
    for (unsigned id = 1; id < 3; ++id)
    {
        assert(block_access_register_slice(id, 0, id * 131072, 65536) == 0);
        assert(block_access_publish_device(id, block_access_generation(id)) == 0);
    }
    for (unsigned id = 0; id < 3; ++id)
    {
        backend_nodes[id].id = id;
        backend_nodes[id].generation = block_access_generation(id);
    }
}

static void every_gate_rejects()
{
    unsigned io = requests(), old_opens = opens, old_closes = closes, old_frees = frees, old_unmounts = unmounts;
    size_t alive = allocations.size();
    char path[] = "0:/keep";
    uint8_t payload[4] = {};
    struct file file = {path, payload, false};
    vfs_node node;
    node.handle = &file;
    node.root = &node;
    struct statfs stats;
    last_error = 0;
    assert(fatfs_mount("/dev/b", &node) == -EIO && last_error == EIO);
    assert(fatfs_format_node(&backend_nodes[2]) == -EIO);
    assert(fatfs_readfile(&file, payload, 0, sizeof(payload)) == size_t(-1));
    assert(fatfs_writefile(&file, payload, 0, sizeof(payload)) == size_t(-1));
    assert(fatfs_mkdir(&file, "child", &node) == -EIO);
    assert(fatfs_mkfile(&file, "child", &node) == -EIO);
    fatfs_open(&file, "child", &node);
    assert(!fatfs_close(&file));
    assert(fatfs_stat(&file, &node) == -EIO);
    assert(fatfs_delete(&file, &node) == -EIO);
    assert(fatfs_rename(&file, "/new") == -EIO);
    fatfs_resize(&file, 9000);
    assert(fatfs_ioctl(&file, 1, nullptr) == -EIO);
    assert(fatfs_poll(&file, 1) == -EIO);
    assert(fatfs_map(&file, nullptr, 0, 4096, 1, 0) == nullptr);
    assert(fatfs_dup(&node) == nullptr);
    assert(fatfs_statfs(&node, &stats) == -EIO);
    assert(dummy() == -EIO);
    assert(fatfs_prepare_unmount(&file) == -EIO);
    assert(fatfs_unmount_checked(&file) == -EIO);
    fatfs_unmount(&file);
    assert(!past_guard && requests() == io && opens == old_opens && closes == old_closes && frees == old_frees &&
           unmounts == old_unmounts && allocations.size() == alive && !fatfs_operate_lock.owner);
}

static vfs_node mounted;
static void mount_a()
{
    assert(fatfs_mount("/dev/a", &mounted) == 0);
    assert(backend_nodes[1].refcount == 2 && allocations.size() == 3);
}

static void normal()
{
    assert(fatfs_lock() && caller.ime_storage_depth == 1);
    assert(fatfs_lock() && caller.ime_storage_depth == 2 && fatfs_operate_lock.rcc == 2);
    fatfs_unlock(); fatfs_unlock();
    assert(!caller.ime_storage_depth && !fatfs_operate_lock.owner);
    auto *creator = new thread_control_block;
    creator->tid = 2001;
    current = creator;
    mount_a();
    assert(fatfs_format_node(&backend_nodes[2]) == 0 && backend_nodes[2].refcount == 1);
    assert(allocations.size() == 3 && !fatfs_operate_lock.owner);
    // A shared mounted lease outlives its creator. Ordinary creator exit must
    // neither poison the mount nor leave a dangling task pointer in its lock.
    creator->status = DEATH;
    block_access_abandon_owner(creator, creator->tid);
    current = &reaper;
    fatfs_quiescent_exit();
    delete creator; // Later operations must not dereference a freed creator.
    assert(fatfs_lock());
    fatfs_unlock();
    BlockAccessToken ticket;
    assert(block_access_io_begin(1, backend_nodes[1].generation, 0, 512, &ticket) == 0);
    block_access_io_end(ticket);
    unsigned before = flushes;
    assert(fatfs_prepare_unmount(mounted.handle) == 0 && flushes == before + 1);
    assert(fatfs_operate_lock.rcc == 1 && fatfs_depth == 1 && drive_prepared[0]);
    auto *cached = static_cast<file_t>(host_malloc(sizeof(struct file)));
    cached->path = static_cast<char *>(host_malloc(8));
    std::strcpy(cached->path, "0:/keep");
    cached->handle = host_malloc(sizeof(FIL));
    cached->is_dir = false;
    assert(fatfs_close(cached));
    assert(fatfs_operate_lock.rcc == 1 && fatfs_depth == 1 && drive_prepared[0]);
    assert(fatfs_unmount_checked(mounted.handle) == 0);
    assert(!fatfs_operate_lock.owner && !fatfs_depth && !reaper.ime_storage_depth && !drive_prepared[0]);
    assert(backend_nodes[1].refcount == 1 && allocations.empty() && !drive_number_mapping[0]);
    BlockAccessToken lease;
    assert(block_access_claim(extent(0), true, &lease) == 0);
    assert(block_access_release(lease) == 0);
}

static void abandon(const std::string &mode)
{
    auto *owner_task = new thread_control_block;
    owner_task->tid = 7001;
    owner_task->referenced = true;
    abandon_backend = mode == "abandon_before_ticket" ? 1 : 2;
    std::thread worker([&]
    {
        current = owner_task;
        (void)fatfs_format_node(&backend_nodes[1]);
        std::abort();
    });
    worker.join();
    assert(fatfs_operate_lock.owner == owner_task && backend_nodes[1].refcount == 2 && allocations.size() == 1);
    assert(drive_number_mapping[0] == &backend_nodes[1] && drive_leases[0]);
    owner_task->status = DEATH;
    owner_task->referenced = false;
    current = &reaper;
    block_access_abandon_owner(owner_task, owner_task->tid);
    fatfs_quiescent_exit();
    assert(!fatfs_operate_lock.owner && !reaper.ime_storage_depth);
    assert(block_access_release(drive_leases[0]) == -EIO);
    every_gate_rejects();
    assert(backend_nodes[1].refcount == 2 && allocations.size() == 1 && !frees && !closes && !unmounts);
    // Hooks run before freeing/reusing this exact address; a fresh monotonic
    // TID must still see the global FAT fail-stop state and poisoned lease.
    owner_task->~thread_control_block();
    new (owner_task) thread_control_block;
    owner_task->tid = 7002;
    current = owner_task;
    every_gate_rejects();
    fatfs_quiescent_exit();
    assert(block_access_release(drive_leases[0]) == -EIO);
    delete owner_task;
    current = &reaper;
}

static void two_waiters()
{
    mount_a();
    assert(fatfs_lock());
    caller.status = DEATH;
    caller.referenced = true;
    std::atomic<unsigned> completed{0};
    auto wait = [&](tcb_t task)
    {
        current = task;
        assert(!fatfs_lock() && !task->ime_storage_depth);
        ++completed;
    };
    std::thread first(wait, &reaper), second(wait, &waiter);
    while (yields.load() < 20) std::this_thread::yield();
    assert(!completed && fatfs_operate_lock.owner == &caller);
    caller.referenced = false;
    first.join(); second.join();
    current = &reaper;
    assert(completed == 2 && !fatfs_operate_lock.owner);
    every_gate_rejects();
    assert(backend_nodes[1].refcount == 2 && allocations.size() == 3);
}

static void tripwire()
{
    mount_a();
    assert(fatfs_lock());
    assert(mutex_unlock(&fatfs_operate_lock) == 0);
    current = &reaper;
    assert(!fatfs_lock()); // New mutex owner, stale outstanding FAT scope.
    every_gate_rejects();
    assert(backend_nodes[1].refcount == 2 && allocations.size() == 3);
}

static void destroyed_mutex()
{
    mount_a();
    assert(mutex_destroy(&fatfs_operate_lock) == 0);
    assert(!fatfs_lock());
    every_gate_rejects();
    assert(backend_nodes[1].refcount == 2 && allocations.size() == 3);
}

static void prepare_failure()
{
    mount_a();
    flush_error = true;
    unsigned before = flushes;
    assert(fatfs_prepare_unmount(mounted.handle) == -EIO && flushes == before + 1);
    every_gate_rejects();
    assert(backend_nodes[1].refcount == 2 && allocations.size() == 3 && !frees && !closes && !unmounts);
}

static void format_preflight_failure()
{
    flush_error = true;
    assert(fatfs_format_node(&backend_nodes[1]) == -EIO);
    assert(flushes == 1 && !writes && !mkfs_calls && !reads && !closes && !unmounts && !frees);
    assert(backend_nodes[1].refcount == 2 && allocations.size() == 1 && drive_number_mapping[0] == &backend_nodes[1]);
    assert(block_access_release(drive_leases[0]) == -EIO);
}

static void abandon_prepared()
{
    auto *owner_task = new thread_control_block;
    owner_task->tid = 8001;
    std::thread worker([&]
    {
        current = owner_task;
        mount_a();
        assert(fatfs_prepare_unmount(mounted.handle) == 0);
        assert(fatfs_operate_lock.rcc == 1 && drive_prepared[0]);
        discard_host_thread();
    });
    worker.join();
    assert(fatfs_operate_lock.owner == owner_task && drive_prepared[0] && allocations.size() == 3);
    owner_task->status = DEATH;
    current = &reaper;
    block_access_abandon_owner(owner_task, owner_task->tid);
    fatfs_quiescent_exit();
    assert(!fatfs_operate_lock.owner && !fatfs_depth && block_access_release(drive_leases[0]) == -EIO);
    every_gate_rejects();
    assert(backend_nodes[1].refcount == 2 && allocations.size() == 3 && !frees && !closes && !unmounts);
    owner_task->~thread_control_block();
    new (owner_task) thread_control_block;
    owner_task->tid = 8002;
    current = owner_task;
    every_gate_rejects();
    delete owner_task;
    current = &reaper;
}

static void late_failure(const std::string &mode)
{
    mount_a();
    assert(fatfs_prepare_unmount(mounted.handle) == 0 && fatfs_operate_lock.rcc == 1);
    close_error = mode == "late_close_failure";
    unmount_error = mode == "late_unmount_failure";
    assert(fatfs_unmount_checked(mounted.handle) == -EIO);
    assert(!fatfs_operate_lock.owner && !fatfs_depth && !current->ime_storage_depth);
    assert(backend_nodes[1].refcount == 2 && allocations.size() == 3 && !frees && !closes);
    assert(block_access_release(drive_leases[0]) == -EIO);
    every_gate_rejects();
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const std::string mode = argv[1];
    setup(mode != "unknown_flush");
    if (mode == "unknown_flush")
    {
        assert(fatfs_format_node(&backend_nodes[1]) == -EOPNOTSUPP);
        assert(!requests() && !mkfs_calls && allocations.empty() && backend_nodes[1].refcount == 1);
    }
    else if (mode == "normal") normal();
    else if (mode == "abandon_before_ticket" || mode == "abandon_live_ticket") abandon(mode);
    else if (mode == "two_waiters") two_waiters();
    else if (mode == "tripwire") tripwire();
    else if (mode == "destroyed_mutex") destroyed_mutex();
    else if (mode == "prepare_flush_failure") prepare_failure();
    else if (mode == "format_flush_failure") format_preflight_failure();
    else if (mode == "abandon_prepared") abandon_prepared();
    else if (mode == "late_close_failure" || mode == "late_unmount_failure") late_failure(mode);
    else std::abort();
    assert(!host_lock_depth && !spin_depth);
    std::printf("PASS actual FAT guard/mutex: %s\n", mode.c_str());
}
