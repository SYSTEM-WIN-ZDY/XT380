// SPDX-License-Identifier: Apache-2.0
#pragma once
// ELF-only page/VFS adapters shared by the native and legacy loader tests.
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <map>
#include <string>
#include <vector>

using std::min;
using std::max;
#define PAGE_SIZE uint64_t(4096)
#define PAGE_MASK (~(PAGE_SIZE - 1))
#define PADDING_DOWN(value, size) ((value) & ~((size) - 1))
#define PADDING_UP(value, size) (((value) + (size) - 1) & ~((size) - 1))
static constexpr uint64_t PTE_PRESENT = 1, PTE_WRITEABLE = 2, PTE_USER = 4;
static constexpr uint64_t PTE_NO_EXECUTE = 1ULL << 63, PTE_FRAME_ALLOCATED = 1ULL << 62;
static constexpr uint64_t USER_DYN_MAIN_BASE = 0x40000000, USER_INTERP_BASE = 0x60000000;
static constexpr unsigned VMA_READ = 1, VMA_WRITE = 2, VMA_EXEC = 4, VMA_TYPE_ANON = 1;
static constexpr int EOK = 0;
struct Mapping { uint64_t physical, flags; };
struct page_directory_t { std::map<uint64_t, Mapping> pages; };
struct vma_t
{
    uint64_t vm_start = 0, vm_end = 0;
    unsigned vm_flags = 0, vm_type = 0;
    char *vm_name = nullptr;
};
struct process_control_block
{
    page_directory_t *pagedir;
    char name[32] = "test-image";
    std::vector<vma_t *> vma_manager;
    bool linux_abi = false;
    uint64_t load_start = 0, aux_phdr = 0, aux_phent = 0, aux_phnum = 0, aux_base = 0;
    uint64_t aux_entry = 0, aux_execfn = 0, elf_size = 0;
    void *elf_file = nullptr;
    explicit process_control_block(page_directory_t *directory) : pagedir(directory) {}
};
using pcb_t = process_control_block *;
struct task { pcb_t parent_group; };
using tcb_t = task *;
struct File { std::vector<uint8_t> bytes; uint64_t size, inode = 1; };
using vfs_node_t = File *;
static page_directory_t parent, unrelated;
static process_control_block caller{&parent};
static task loader{&caller};
static page_directory_t *active = &parent;
static bool interrupts_enabled = true;
static unsigned scheduler_depth, preemptions, lazy_faults;
static int missing_page = -1;
static int alloc_failure = -1, map_failure = -1, permission_failure = -1, vma_failure = -1;
static unsigned held_locks;
static std::map<std::string, File> files;
static std::map<uint64_t, uint64_t> owned_frames;
static inline tcb_t get_current_task() { return &loader; }
static inline bool check_user_overflow(uint64_t address, uint64_t size)
{ return address >= (uint64_t(1) << 47) || size > (uint64_t(1) << 47) - address; }
static inline void preempt()
{
    assert(interrupts_enabled && scheduler_depth == 0 && !held_locks && active == caller.pagedir);
    active = &unrelated;
    // A timer resumes this loader's own TCB and therefore its parent CR3.
    active = loader.parent_group->pagedir;
    ++preemptions;
}
static inline uint64_t alloc_frames(uint64_t pages)
{
    preempt();
    if (alloc_failure == 0) return 0;
    if (alloc_failure > 0) --alloc_failure;
    uint64_t physical = reinterpret_cast<uintptr_t>(std::aligned_alloc(PAGE_SIZE, pages * PAGE_SIZE));
    if (physical) owned_frames[physical] = pages;
    return physical;
}
static inline void free_frames(uint64_t physical, uint64_t pages)
{
    preempt();
    assert(owned_frames.at(physical) == pages && owned_frames.erase(physical) == 1);
    std::free(reinterpret_cast<void *>(physical));
}
static inline uint64_t virt_to_phys(uint64_t address) { return address; }
static inline void *phys_to_virt(uint64_t physical) { return reinterpret_cast<void *>(physical); }
static inline uint64_t translate_address(page_directory_t *directory, uint64_t address)
{
    preempt();
    auto found = directory->pages.find(address & PAGE_MASK);
    return found == directory->pages.end() ? 0 : found->second.physical + (address & (PAGE_SIZE - 1));
}
static inline bool page_table_get_flags(page_directory_t *directory, uint64_t address, uint64_t *flags)
{
    auto found = directory->pages.find(address & PAGE_MASK);
    if (found == directory->pages.end()) return false;
    *flags = found->second.flags;
    return true;
}
static inline int lazy_tryalloc(pcb_t, uint64_t) { ++lazy_faults; return -ENOMEM; }
#include <mm/uaccess.h>

static inline void page_map_range_to_random(page_directory_t *directory, uint64_t address, uint64_t length, uint64_t flags)
{
    assert(directory != &parent && directory != &unrelated);
    for (uint64_t offset = 0; offset < length; offset += PAGE_SIZE)
    {
        preempt();
        if (int(offset / PAGE_SIZE) == missing_page) continue;
        auto old = directory->pages.find(address + offset);
        if (old != directory->pages.end()) free_frames(old->second.physical, 1);
        uint64_t physical = alloc_frames(1);
        assert(physical);
        // Poison pages so the production zeroing path, including segment gaps
        // and unaligned BSS, is verified rather than supplied by this mock.
        std::memset(phys_to_virt(physical), 0xa5, PAGE_SIZE);
        directory->pages[address + offset] = {physical, flags};
    }
}
static inline vma_t *vma_alloc()
{
    preempt();
    if (vma_failure == 0) return nullptr;
    if (vma_failure > 0) --vma_failure;
    return new vma_t;
}
static inline vma_t *vma_find_intersection(std::vector<vma_t *> *manager, uint64_t start, uint64_t end)
{
    for (auto *vma : *manager)
        if (start < vma->vm_end && vma->vm_start < end) return vma;
    return nullptr;
}
static inline int vma_insert(std::vector<vma_t *> *manager, vma_t *vma)
{
    preempt();
    if (vma_find_intersection(manager, vma->vm_start, vma->vm_end)) return -1;
    manager->push_back(vma);
    return 0;
}
static inline void vma_remove(std::vector<vma_t *> *manager, vma_t *vma)
{
    preempt();
    auto found = std::find(manager->begin(), manager->end(), vma);
    assert(found != manager->end());
    manager->erase(found);
}
static inline void vma_free(vma_t *vma) { preempt(); std::free(vma->vm_name); delete vma; }
static inline bool page_map_new_user_page(page_directory_t *directory, uint64_t address, uint64_t physical, uint64_t flags)
{
    preempt();
    assert(directory != &parent && directory != &unrelated);
    assert((flags & PTE_NO_EXECUTE) && (flags & PTE_WRITEABLE));
    if (map_failure == 0 || directory->pages.count(address)) return false;
    if (map_failure > 0) --map_failure;
    directory->pages[address] = {physical, flags};
    return true;
}
static inline bool page_seal_private_image(page_directory_t *, uint64_t, uint64_t)
{
    // A native image never uses Linux fork sharing.
    assert(false);
    return false;
}
static inline bool page_table_update_flags(page_directory_t *directory, uint64_t address, uint64_t flags)
{
    preempt();
    assert(!(flags & PTE_WRITEABLE) || (flags & PTE_NO_EXECUTE));
    if (permission_failure == 0) return false;
    if (permission_failure > 0) --permission_failure;
    auto found = directory->pages.find(address);
    if (found == directory->pages.end()) return false;
    found->second.flags = flags | (found->second.flags & PTE_FRAME_ALLOCATED);
    return true;
}
static inline void unmap_page_range(page_directory_t *directory, uint64_t address, uint64_t size)
{
    for (uint64_t offset = 0; offset < size; offset += PAGE_SIZE)
    {
        auto found = directory->pages.find(address + offset);
        if (found == directory->pages.end()) continue;
        free_frames(found->second.physical, 1);
        directory->pages.erase(found);
    }
}
static inline File *vfs_open(const char *path)
{ preempt(); auto found = files.find(path); return found == files.end() ? nullptr : &found->second; }
static inline void vfs_close(File *) { preempt(); }
static inline size_t vfs_read(File *file, uint8_t *out, size_t offset, size_t length)
{ preempt(); assert(offset + length <= file->size); std::memcpy(out, file->bytes.data() + offset, length); return length; }
static inline void write_serial_fmt(const char *, ...) { preempt(); }
static inline bool try_write_serial_fmt(const char *, ...) { preempt(); return true; }
static inline uint64_t bootNanoTime() { return 0; }
static inline int permissions_file_error() { return 0; }
static inline void pr_warn(const char *) { preempt(); }

static inline void release(process_control_block &process)
{
    for (auto &mapping : process.pagedir->pages) free_frames(mapping.second.physical, 1);
    process.pagedir->pages.clear();
    for (auto *vma : process.vma_manager) { std::free(vma->vm_name); delete vma; }
    process.vma_manager.clear();
}
