// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>
#include <algorithm>
constexpr uint64_t PAGE_SIZE = 4096, PAGE_MASK = ~(PAGE_SIZE - 1);
constexpr uint64_t USER_MMAP_START = 0x400000000000, USER_BRK_START = 0x700000000000;
constexpr uint64_t MAP_ANONYMOUS = 0x20, MAP_PRIVATE = 2, MAP_SHARED = 1, MAP_FIXED = 0x10;
constexpr uint64_t MAP_FIXED_NOREPLACE = 0x100000;
constexpr uint64_t PROT_NONE = 0, PROT_READ = 1, PROT_WRITE = 2, PROT_EXEC = 4;
constexpr uint64_t PTE_USER = 4, PTE_PRESENT = 1, PTE_WRITEABLE = 2, PTE_NO_EXECUTE = uint64_t(1) << 63;
constexpr uint64_t VMA_READ = 1, VMA_WRITE = 2, VMA_EXEC = 4, VMA_SHARED = 8, VMA_ANON = 16;
constexpr uint64_t VMA_MEMFILE = 0x40, VMA_FILE_SHARED = 0x80, VMA_FILE_MAYWRITE = 0x100, VMA_RENDER = 0x200;
constexpr int file_none = 1, file_delete = 0x4000, file_unlinked = 0x8000;
constexpr int O_PATH = 0x200000, O_ACCMODE = 3, O_WRONLY = 1, O_RDWR = 2;
constexpr int VMA_TYPE_ANON = 0, VMA_TYPE_FILE = 1, file_dir = 2, file_fbdev = 0x20;
struct vma_t
{
    uint64_t vm_start = 0, vm_end = 0, vm_flags = 0;
    int vm_type = 0, vm_fd = 0;
    int64_t vm_offset = 0;
    bool pinned = false;
};
struct vma_manager_t { std::vector<vma_t *> entries; };
struct page_directory_t {} directory;
struct Process { page_directory_t *pagedir = &directory; vma_manager_t vma_manager; uint64_t mmap_start = USER_MMAP_START; } process;
using pcb_t = Process *;
struct Task { Process *parent_group; } task{&process};
Task *get_current_task() { return &task; }
struct Node { int type = 1; } node;
bool gfx_render_is_file(Node *) { return false; }
bool memfile_is_node(Node *) { return false; }
bool tmpfs_is_memory_file(Node *) { return false; }
bool vfs_is_readonly(Node *) { return false; }
uint64_t linux_data_bytes_in_range(pcb_t, uint64_t, uint64_t) { return 0; }
bool linux_data_limit_allows(pcb_t, uint64_t, uint64_t) { return true; }
unsigned pins;
bool fail_unmap;
bool vma_pin_file(vma_t *vma, Node *owner)
{
    assert(owner == &node && !vma->pinned);
    vma->pinned = true;
    ++pins;
    return true;
}
struct fd_file_handle { Node *node; int flags = 0; } file{&node};
struct FdOperation { int acquire(int fd) { return fd >= 0 ? 0 : -EBADF; } fd_file_handle *get() { return &file; } };
std::mutex mm_gate;
thread_local bool locked = false;
void mm_op_lock_acquire() { assert(!locked); mm_gate.lock(); locked = true; }
void mm_op_lock_release() { assert(locked); locked = false; mm_gate.unlock(); }
bool align_up_u64(uint64_t n, uint64_t alignment, uint64_t *result)
{
    if (n > UINT64_MAX - alignment + 1) return false;
    *result = (n + alignment - 1) & ~(alignment - 1);
    return true;
}
bool check_user_overflow(uint64_t address, uint64_t length)
{ return address >= uint64_t(1) << 47 || length > (uint64_t(1) << 47) - address; }
vma_t *vma_find_intersection(vma_manager_t *manager, uint64_t start, uint64_t end)
{
    assert(locked);
    for (auto *vma : manager->entries) if (start < vma->vm_end && end > vma->vm_start) return vma;
    return nullptr;
}
uint64_t loader_page;
bool page_table_next_mapped(page_directory_t *, uint64_t start, uint64_t end, uint64_t *occupied)
{
    assert(locked && occupied);
    if (!loader_page || loader_page < start || loader_page >= end) return false;
    *occupied = loader_page;
    return true;
}
vma_t *vma_alloc() { return new vma_t; }
void vma_free(vma_t *vma)
{
    if (vma->pinned) { assert(pins); --pins; }
    delete vma;
}
int vma_insert(vma_manager_t *manager, vma_t *vma) { assert(locked); manager->entries.push_back(vma); return 0; }
void vma_remove(vma_manager_t *manager, vma_t *vma)
{ auto &entries = manager->entries; entries.erase(std::find(entries.begin(), entries.end(), vma)); }
int vma_unmap_range(vma_manager_t *manager, uint64_t start, uint64_t end)
{
    if (fail_unmap) return -1;
    while (auto *vma = vma_find_intersection(manager, start, end)) { vma_remove(manager, vma); vma_free(vma); }
    return 0;
}
void unmap_virtual_page(Process *, uint64_t, uint64_t) { assert(locked); }
void unmap_page_range(page_directory_t *, uint64_t, uint64_t) { assert(locked); }
uint64_t file_result = uint64_t(-EOPNOTSUPP), lazy_flags;
void *vfs_map(Node *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) { return reinterpret_cast<void *>(file_result); }
bool lazy_infoalloc(Process *, uint64_t, uint64_t, uint64_t, uint64_t flags)
{ assert(locked); lazy_flags = flags; return true; }
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define sys_(name, ...) uint64_t sys_##name(__VA_ARGS__)
#include "mmap.inc"

static void check_no_replace()
{
    constexpr uint64_t flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE;
    constexpr uint64_t high = 0x7ffffe000000, size = 0x1ff0000, limit = (1ULL << 47) - PAGE_SIZE;
    const uint64_t cursor = process.mmap_start;
    auto &entries = process.vma_manager.entries;
    const size_t before = entries.size();
    assert(sys_mmap(high, size, PROT_NONE, flags, -1, 0) == high);
    assert(lazy_flags == (MAP_PRIVATE | MAP_ANONYMOUS));
    auto *reservation = entries.back();
    assert(sys_mmap(high, PAGE_SIZE, PROT_WRITE, flags | MAP_FIXED, -1, 0) == uint64_t(-EEXIST));
    assert(sys_mmap(high - PAGE_SIZE, PAGE_SIZE + 1, PROT_READ, flags, -1, 0) == uint64_t(-EEXIST));
    assert(sys_mmap(high + size - PAGE_SIZE, PAGE_SIZE * 2, PROT_READ,
                    MAP_PRIVATE | MAP_FIXED_NOREPLACE, 5, 0) == uint64_t(-EEXIST));
    assert(!locked && pins == 0 && entries.size() == before + 1 && entries.back() == reservation);
    assert(reservation->vm_start == high && reservation->vm_end == high + size && reservation->vm_flags == VMA_ANON);
    assert(sys_mmap(high + size, PAGE_SIZE, PROT_NONE, flags, -1, 0) == high + size);
    assert(sys_mmap(high + 1, PAGE_SIZE, PROT_READ, flags, -1, 0) == uint64_t(-EINVAL));
    assert(sys_mmap(limit - PAGE_SIZE, PAGE_SIZE + 1, PROT_READ, flags, -1, 0) == uint64_t(-ENOMEM));
    assert(sys_mmap(1ULL << 47, PAGE_SIZE, PROT_READ, flags, -1, 0) == uint64_t(-ENOMEM));
    assert(sys_mmap(UINT64_MAX & PAGE_MASK, PAGE_SIZE, PROT_READ, flags, -1, 0) == uint64_t(-ENOMEM));
    loader_page = 0x140000000;
    assert(sys_mmap(loader_page - PAGE_SIZE, 2 * PAGE_SIZE, PROT_READ, flags, -1, 0) == uint64_t(-EEXIST));
    loader_page = 0;
    assert(!locked && entries.size() == before + 2 && process.mmap_start == cursor);

    // Contending for a single low page must not silently relocate a loser.
    constexpr uint64_t address = 0x7ffe0000;
    uint64_t results[8] = {};
    std::vector<std::thread> workers;
    for (auto &result : results)
        workers.emplace_back([&result] {
            result = sys_mmap(address, PAGE_SIZE, PROT_NONE, flags, -1, 0);
            assert(!locked);
        });
    for (auto &worker : workers) worker.join();
    unsigned wins = 0;
    for (uint64_t result : results)
    {
        if (result == address) ++wins;
        else assert(result == uint64_t(-EEXIST));
    }
    assert(wins == 1 && entries.size() == before + 3 && process.mmap_start == cursor);
}

int main()
{
    check_no_replace();
    constexpr uint64_t flags = MAP_ANONYMOUS | MAP_PRIVATE;
    // A collision at a low hint must select the next hole, rather than reject
    // a valid executable-adjacent request or replace the executable's VMA.
    auto *image = new vma_t;
    image->vm_start = 0x400000; image->vm_end = 0x1000000;
    process.vma_manager.entries.push_back(image);
    assert(sys_mmap(0x800000, 0x20000000, PROT_NONE, flags, -1, 0) == 0x1000000);
    assert(image->vm_start == 0x400000 && image->vm_end == 0x1000000);
    assert(sys_mmap(0x3600f2c00000, 0x7f000, PROT_READ | PROT_WRITE, flags, -1, 0) == 0x3600f2c00000);
    assert(sys_mmap(UINT64_MAX - PAGE_SIZE, PAGE_SIZE, PROT_READ, flags, -1, 0) == USER_MMAP_START);
    uint64_t fixed = sys_mmap(0x30000000, PAGE_SIZE, PROT_NONE, flags | MAP_FIXED, -1, 0);
    assert(fixed == 0x30000000 && !(lazy_flags & MAP_FIXED));
    assert(sys_mmap(0x30000001, PAGE_SIZE, PROT_NONE, flags | MAP_FIXED, -1, 0) == uint64_t(-EINVAL));
    size_t before = process.vma_manager.entries.size();
    assert(sys_mmap(0, PAGE_SIZE, PROT_READ, MAP_PRIVATE, 5, 0) == uint64_t(-EOPNOTSUPP));
    assert(process.vma_manager.entries.size() == before && !locked);
    // MAP_FIXED can fail after acquiring the new file pin. The old
    // reservation must survive and the failed replacement must release it.
    assert(pins == 0);
    fail_unmap = true;
    assert(sys_mmap(fixed, PAGE_SIZE, PROT_READ, MAP_FIXED | MAP_PRIVATE, 5, 0) == uint64_t(-ENOMEM));
    assert(!locked && !pins && process.vma_manager.entries.size() == before);
    assert(process.vma_manager.entries.back()->vm_start == fixed);
    fail_unmap = false;
    file.flags = O_PATH;
    assert(sys_mmap(0, PAGE_SIZE, PROT_READ, MAP_SHARED, 5, 0) == uint64_t(-EBADF));
    file.flags = O_WRONLY;
    assert(sys_mmap(0, PAGE_SIZE, PROT_READ, MAP_SHARED, 5, 0) == uint64_t(-EACCES));
    file.flags = O_RDWR;
    assert(sys_mmap(0, PAGE_SIZE, PROT_WRITE, MAP_SHARED, 5, 0) == uint64_t(-EOPNOTSUPP));
    assert(process.vma_manager.entries.size() == before && !locked);
    file_result = 0x30001000;
    assert(sys_mmap(file_result, PAGE_SIZE, PROT_READ, MAP_SHARED, 5, 0) == file_result);
    assert(process.vma_manager.entries.back()->vm_flags ==
           (VMA_READ | VMA_SHARED | VMA_FILE_SHARED | VMA_FILE_MAYWRITE));
    assert(pins == 1);
    for (auto *vma : process.vma_manager.entries) vma_free(vma);
    assert(pins == 0);
}
