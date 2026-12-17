// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <epf.h>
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
static constexpr uint64_t PTE_SHARED_FRAME = 1ULL << 9, PTE_PRIVATE_IMAGE = 1ULL << 10;
static constexpr uint64_t USER_DYN_MAIN_BASE = 0x40000000, USER_INTERP_BASE = 0x60000000;
static constexpr uint64_t USER_MMAP_START = 0x400000000000, EHDR_START_ADDR = 0x300000000000;
static constexpr uint64_t XJ380_PRIVATE_MESSAGE_REVERT_ADDRESS = 0x11717450000;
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
struct lock_node { void *data; lock_node *next; };
struct lock_queue { bool lock = false; lock_node *head = nullptr; };
struct mm_virtual_page_t { uint64_t start, count; };
#define queue_foreach(queue, node) for (auto *node = (queue)->head; node; node = node->next)
struct process_control_block
{
    page_directory_t *pagedir;
    char name[32] = "test-image";
    std::vector<vma_t *> vma_manager;
    lock_queue *virt_queue = nullptr;
    bool linux_abi = false;
    uint64_t load_start = 0, aux_phdr = 0, aux_phent = 0, aux_phnum = 0, aux_base = 0;
    uint64_t aux_entry = 0, aux_execfn = 0, elf_size = 0;
    void *elf_file = nullptr;
    explicit process_control_block(page_directory_t *directory) : pagedir(directory) {}
};
using pcb_t = process_control_block *;
struct task { pcb_t parent_group; };
using tcb_t = task *;
struct File
{
    std::vector<uint8_t> bytes;
    uint64_t size;
    uint64_t inode = 1;
    unsigned type = 1, fsid = 2;
};
using vfs_node_t = File *;
static page_directory_t parent, unrelated;
static process_control_block caller{&parent};
static task loader{&caller};
static page_directory_t *active = &parent;
static bool interrupts_enabled = true;
static unsigned scheduler_depth, preemptions, lazy_faults;
static int alloc_failure = -1, map_failure = -1, permission_failure = -1, vma_failure = -1;
static int file_read_error;
static bool file_short_read;
static std::vector<std::pair<size_t, size_t>> *record_file_reads;
static unsigned held_locks;
static bool entropy_available = true;
static uint64_t random_value = 0x123456;
static std::map<std::string, File> files;
static std::map<uint64_t, uint64_t> owned_frames;
static tcb_t get_current_task() { return &loader; }
static bool check_user_overflow(uint64_t address, uint64_t size)
{ return address >= (uint64_t(1) << 47) || size > (uint64_t(1) << 47) - address; }
static void preempt()
{
    assert(interrupts_enabled && scheduler_depth == 0 && !held_locks && active == caller.pagedir);
    active = &unrelated;
    // A timer resumes this loader's own TCB and therefore its parent CR3.
    active = loader.parent_group->pagedir;
    ++preemptions;
}
static uint64_t alloc_frames(uint64_t pages)
{
    preempt();
    if (alloc_failure == 0) return 0;
    if (alloc_failure > 0) --alloc_failure;
    uint64_t physical = reinterpret_cast<uintptr_t>(std::aligned_alloc(PAGE_SIZE, pages * PAGE_SIZE));
    if (physical)
    {
        // Keep tests for BSS and padding independent of what alloc_frames returns.
        std::memset(reinterpret_cast<void *>(physical), 0xa5, pages * PAGE_SIZE);
        owned_frames[physical] = pages;
    }
    return physical;
}
static void free_frames(uint64_t physical, uint64_t pages)
{
    preempt();
    assert(owned_frames.at(physical) == pages && owned_frames.erase(physical) == 1);
    std::free(reinterpret_cast<void *>(physical));
}
static uint64_t virt_to_phys(uint64_t address) { return address; }
static void *phys_to_virt(uint64_t physical) { return reinterpret_cast<void *>(physical); }
static uint64_t translate_address(page_directory_t *directory, uint64_t address)
{
    preempt();
    auto found = directory->pages.find(address & PAGE_MASK);
    return found == directory->pages.end() ? 0 : found->second.physical + (address & (PAGE_SIZE - 1));
}
static bool page_table_get_flags(page_directory_t *directory, uint64_t address, uint64_t *flags)
{
    auto found = directory->pages.find(address & PAGE_MASK);
    if (found == directory->pages.end()) return false;
    *flags = found->second.flags;
    return true;
}
static int lazy_tryalloc(pcb_t, uint64_t) { ++lazy_faults; return -ENOMEM; }
#include <mm/uaccess.h>

static void spin_lock(bool *lock) { assert(!*lock); *lock = true; ++held_locks; }
static void spin_unlock(bool *lock) { assert(*lock); *lock = false; --held_locks; }
static vma_t *vma_alloc()
{
    preempt();
    if (vma_failure == 0) return nullptr;
    if (vma_failure > 0) --vma_failure;
    return new vma_t;
}
static vma_t *vma_find_intersection(std::vector<vma_t *> *manager, uint64_t start, uint64_t end)
{
    for (auto *vma : *manager)
        if (start < vma->vm_end && vma->vm_start < end) return vma;
    return nullptr;
}
static int vma_insert(std::vector<vma_t *> *manager, vma_t *vma)
{
    preempt();
    if (vma_find_intersection(manager, vma->vm_start, vma->vm_end)) return -1;
    manager->push_back(vma);
    return 0;
}
static void vma_remove(std::vector<vma_t *> *manager, vma_t *vma)
{
    preempt();
    auto found = std::find(manager->begin(), manager->end(), vma);
    assert(found != manager->end());
    manager->erase(found);
}
static void vma_free(vma_t *vma) { preempt(); std::free(vma->vm_name); delete vma; }
static bool page_map_new_user_page(page_directory_t *directory, uint64_t address, uint64_t physical, uint64_t flags)
{
    preempt();
    assert(directory != &parent && directory != &unrelated);
    if (address >= EPF_HANDOFF_ADDRESS && address < EPF_HANDOFF_ADDRESS + 5 * PAGE_SIZE)
        assert((flags & PTE_NO_EXECUTE) && !(flags & PTE_WRITEABLE));
    else assert(flags & PTE_WRITEABLE);
    if (map_failure == 0 || directory->pages.count(address)) return false;
    if (map_failure > 0) --map_failure;
    directory->pages[address] = {physical, flags};
    return true;
}
static bool page_table_update_flags(page_directory_t *directory, uint64_t address, uint64_t flags)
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
static bool page_seal_private_image(page_directory_t *directory, uint64_t start, uint64_t end)
{
    for (uint64_t page = start; page < end; page += PAGE_SIZE)
    {
        if (permission_failure == 0) return false;
        if (permission_failure > 0) --permission_failure;
        auto &flags = directory->pages.at(page).flags;
        assert((flags & PTE_FRAME_ALLOCATED) && (flags & PTE_WRITEABLE));
        flags = (flags & ~(PTE_WRITEABLE | PTE_FRAME_ALLOCATED)) | PTE_SHARED_FRAME | PTE_PRIVATE_IMAGE;
    }
    return true;
}
static void unmap_page_range(page_directory_t *directory, uint64_t address, uint64_t size)
{
    for (uint64_t offset = 0; offset < size; offset += PAGE_SIZE)
    {
        auto found = directory->pages.find(address + offset);
        if (found == directory->pages.end()) continue;
        free_frames(found->second.physical, 1);
        directory->pages.erase(found);
    }
}
static File *vfs_open(const char *path)
{ preempt(); auto found = files.find(path); return found == files.end() ? nullptr : &found->second; }
static void vfs_close(File *) { preempt(); }
static size_t vfs_read(File *file, uint8_t *out, size_t offset, size_t length)
{
    preempt();
    if (record_file_reads) record_file_reads->emplace_back(offset, length);
    if (file_read_error) return size_t(-1);
    assert(offset + length <= file->size);
    if (file_short_read && length) --length;
    std::memcpy(out, file->bytes.data() + offset, length);
    return length;
}
static void write_serial_fmt(const char *, ...) { preempt(); }
static bool try_write_serial_fmt(const char *, ...) { preempt(); return true; }
static uint64_t bootNanoTime() { return 0; }
static int permissions_file_error() { return file_read_error; }
static void pr_warn(const char *) { preempt(); }
static bool get_secure_random_bytes(void *buffer, size_t size)
{
    preempt();
    assert(size == sizeof(random_value));
    if (!entropy_available) return false;
    std::memcpy(buffer, &random_value, size);
    ++random_value;
    return true;
}
#include "epf.production.inc"
#include "production.inc"

static File executable(bool dynamic = false, const char *interpreter = nullptr)
{
    File file{std::vector<uint8_t>(3 * PAGE_SIZE), 3 * PAGE_SIZE};
    auto *header = reinterpret_cast<Elf64_Ehdr *>(file.bytes.data());
    std::memcpy(header->e_ident, ELFMAG, SELFMAG);
    header->e_type = dynamic ? ET_DYN : ET_EXEC;
    header->e_phoff = sizeof(*header);
    header->e_phentsize = sizeof(Elf64_Phdr);
    header->e_phnum = interpreter ? 2 : 1;
    uint64_t address = dynamic ? 0x13 : 0x400013;
    header->e_entry = address + 32;
    auto *program = reinterpret_cast<Elf64_Phdr *>(file.bytes.data() + header->e_phoff);
    program[0].p_type = PT_LOAD;
    program[0].p_flags = PF_R | PF_W | PF_X;
    program[0].p_offset = PAGE_SIZE;
    program[0].p_vaddr = address;
    program[0].p_filesz = PAGE_SIZE + 137;
    program[0].p_memsz = 3 * PAGE_SIZE + 29;
    for (uint64_t i = 0; i < program[0].p_filesz; ++i) file.bytes[PAGE_SIZE + i] = uint8_t(i * 7 + 3);
    if (interpreter)
    {
        program[1].p_type = PT_INTERP;
        program[1].p_offset = 512;
        program[1].p_filesz = std::strlen(interpreter) + 1;
        std::memcpy(file.bytes.data() + 512, interpreter, program[1].p_filesz);
    }
    return file;
}
static void release(process_control_block &process)
{
    for (auto &mapping : process.pagedir->pages) free_frames(mapping.second.physical, 1);
    process.pagedir->pages.clear();
    for (auto *vma : process.vma_manager) { std::free(vma->vm_name); delete vma; }
    process.vma_manager.clear();
}
static void check_image(process_control_block &process, uint64_t bias, const File &file, unsigned index = 0)
{
    auto *header = reinterpret_cast<const Elf64_Ehdr *>(file.bytes.data());
    auto *program = reinterpret_cast<const Elf64_Phdr *>(file.bytes.data() + header->e_phoff) + index;
    uint64_t start = bias + program[0].p_vaddr;
    uint64_t page_start = start & PAGE_MASK;
    uint64_t page_end = PADDING_UP(start + program[0].p_memsz, PAGE_SIZE);
    for (uint64_t address = page_start; address < page_end; ++address)
    {
        auto page = process.pagedir->pages.at(address & PAGE_MASK);
        uint8_t actual = static_cast<uint8_t *>(phys_to_virt(page.physical))[address & (PAGE_SIZE - 1)];
        uint8_t expected = address >= start && address < start + program[0].p_filesz ?
                           file.bytes[program[0].p_offset + address - start] : 0;
        assert(actual == expected);
    }
}

static void check_sparse_linux_image()
{
    // Keep the relative address of Linux QQ's relocated PT_INTERP / PT_LOAD,
    // with small file-backed payloads and BSS on both sides of the hole.
    constexpr uint64_t distant = 0x43da3000;
    constexpr uint64_t low = USER_DYN_MAIN_BASE, high = low + distant;
    char path[] = "/sparse";
    File &file = files[path] = executable(true, "/ld.so");
    files["/ld.so"] = executable(true);
    auto *header = reinterpret_cast<Elf64_Ehdr *>(file.bytes.data());
    auto *segments = reinterpret_cast<Elf64_Phdr *>(file.bytes.data() + header->e_phoff);
    header->e_phnum = 3;
    header->e_entry = 0x300;
    segments[0].p_offset = segments[0].p_vaddr = 0;
    segments[0].p_memsz = PAGE_SIZE + 300;
    segments[0].p_flags = PF_R | PF_X;
    segments[1].p_offset = 2 * PAGE_SIZE;
    segments[1].p_vaddr = distant;
    std::memcpy(file.bytes.data() + segments[1].p_offset, "/ld.so", sizeof("/ld.so"));
    segments[2] = segments[1];
    segments[2].p_type = PT_LOAD;
    segments[2].p_flags = PF_R | PF_W;
    segments[2].p_filesz = 127;
    segments[2].p_memsz = PAGE_SIZE + 17;

    page_directory_t image;
    process_control_block process{&image};
    const size_t baseline = owned_frames.size();
    auto empty = [&]() {
        assert(image.pages.empty() && process.vma_manager.empty() && owned_frames.size() == baseline);
    };
    assert(parse_elf_file(path, &process) == USER_INTERP_BASE + 0x33);
    assert(process.linux_abi && process.aux_base == USER_INTERP_BASE && process.aux_entry == low + 0x300);
    assert(process.load_start == low && process.aux_phdr == low + sizeof(Elf64_Ehdr));
    assert(image.pages.size() == 8 && owned_frames.size() == baseline + 8 && process.vma_manager.size() == 3);
    check_image(process, low, file);
    check_image(process, low, file, 2);
    check_image(process, USER_INTERP_BASE, files.at("/ld.so"));
    assert(image.pages.at(low).flags == (PTE_PRESENT | PTE_USER | PTE_SHARED_FRAME | PTE_PRIVATE_IMAGE));
    assert(image.pages.at(high).flags == (PTE_PRESENT | PTE_USER | PTE_FRAME_ALLOCATED | PTE_WRITEABLE | PTE_NO_EXECUTE));
    assert(vma_find_intersection(&process.vma_manager, low, low + 1)->vm_flags == (VMA_READ | VMA_EXEC));
    assert(vma_find_intersection(&process.vma_manager, high, high + 1)->vm_flags == (VMA_READ | VMA_WRITE));
    uint8_t byte_to_write = 1;
    assert(!copy_to_user_pagedir(&image, (void *)low, &byte_to_write, 1));
    assert(!vma_find_intersection(&process.vma_manager, low + 2 * PAGE_SIZE, USER_INTERP_BASE));
    assert(!vma_find_intersection(&process.vma_manager, USER_INTERP_BASE + 4 * PAGE_SIZE, high));
    release(process);
    empty();

    // Fail partway into the second range or while reserving its VMA. An
    // unrelated page inside the gap must survive every rollback unmodified.
    constexpr uint64_t gap = USER_INTERP_BASE - PAGE_SIZE;
    const uint64_t sentinel = alloc_frames(1);
    image.pages[gap] = {sentinel, PTE_PRESENT | PTE_USER};
    for (int *failure : {&alloc_failure, &map_failure, &vma_failure, &permission_failure})
    {
        *failure = failure == &vma_failure || failure == &permission_failure ? 1 : 3;
        assert(int64_t(parse_elf_file(path, &process)) == -ENOMEM && *failure == 0);
        *failure = -1;
        assert(process.vma_manager.empty() && owned_frames.size() == baseline + 1);
        assert(image.pages.size() == 1 && image.pages.at(gap).physical == sentinel);
        assert(*static_cast<uint8_t *>(phys_to_virt(sentinel)) == 0xa5);
    }
    // A pre-existing mapping in the second range is a conflict, never
    // owned by the loader. Check the PTE and VMA insertion paths separately.
    image.pages.clear();
    image.pages[high + PAGE_SIZE] = {sentinel, PTE_PRESENT | PTE_USER};
    assert(int64_t(parse_elf_file(path, &process)) < 0);
    assert(image.pages.size() == 1 && image.pages.at(high + PAGE_SIZE).physical == sentinel);
    assert(*static_cast<uint8_t *>(phys_to_virt(sentinel)) == 0xa5 && process.vma_manager.empty());
    release(process);
    empty();
    auto *reserved = vma_alloc();
    reserved->vm_start = high;
    reserved->vm_end = high + PAGE_SIZE;
    assert(vma_insert(&process.vma_manager, reserved) == 0);
    assert(int64_t(parse_elf_file(path, &process)) < 0);
    assert(process.vma_manager.size() == 1 && process.vma_manager.front() == reserved && image.pages.empty());
    release(process);
    empty();

    // Two byte-disjoint segments can share their boundary page. Both file
    // payloads and the BSS tail must survive, with just one frame per page.
    segments[1] = segments[2];
    segments[1].p_offset = segments[1].p_vaddr = PAGE_SIZE + 1024;
    segments[1].p_filesz = 13;
    segments[1].p_memsz = PAGE_SIZE;
    assert(parse_elf_file(path, &process) == low + 0x300);
    assert(image.pages.size() == 5 && process.vma_manager.size() == 4);
    assert(image.pages.at(low).flags & PTE_PRIVATE_IMAGE);
    const auto mixed = image.pages.at(low + PAGE_SIZE).flags;
    assert((mixed & PTE_WRITEABLE) && !(mixed & (PTE_PRIVATE_IMAGE | PTE_SHARED_FRAME | PTE_NO_EXECUTE)));
    assert(image.pages.at(low + 2 * PAGE_SIZE).flags & PTE_NO_EXECUTE);
    auto byte = [&](uint64_t relative) {
        return *static_cast<uint8_t *>(phys_to_virt(translate_address(&image, low + relative)));
    };
    assert(byte(PAGE_SIZE) == file.bytes[PAGE_SIZE] && byte(PAGE_SIZE + 299) == 0);
    assert(byte(PAGE_SIZE + 1024) == file.bytes[PAGE_SIZE + 1024] && byte(2 * PAGE_SIZE) == 0);
    release(process);
    empty();

    // The two 512 MiB ranges exactly exhaust the unique-page budget, even
    // with the overlapping segment. Stop at the first frame instead of
    // materializing 1 GiB. One additional byte needs a whole extra page.
    segments[0].p_memsz = segments[2].p_memsz = 1ULL << 29;
    alloc_failure = 0;
    assert(int64_t(parse_elf_file(path, &process)) == -ENOMEM);
    ++segments[2].p_memsz;
    assert(int64_t(parse_elf_file(path, &process)) == -ENOEXEC);
    alloc_failure = -1;
    empty();
    files.erase(path);
}

static void check_epf();
static void check_epf_interpreter();

int main()
{
    // A denied read must retain its VFS errno; a genuine short read is EIO.
    // Both paths release the complete temporary file image without publishing it.
    File rejected = executable();
    uint8_t *rejected_image = nullptr;
    uint64_t rejected_size = 0;
    for (int error : {EACCES, EIO})
    {
        file_read_error = error;
        assert(read_vfs_file(&rejected, &rejected_image, &rejected_size) == -error);
        assert(!rejected_image && !rejected_size && owned_frames.empty());
    }
    file_read_error = 0;
    file_short_read = true;
    assert(read_vfs_file(&rejected, &rejected_image, &rejected_size) == -EIO);
    assert(!rejected_image && !rejected_size && owned_frames.empty());
    file_short_read = false;

    // Identical parent virtual addresses must remain untouched, even while
    // every mapping/translation/allocation simulates a timer task switch.
    uint64_t parent_page = alloc_frames(1);
    std::memset(phys_to_virt(parent_page), 0x5a, PAGE_SIZE);
    parent.pages[0x400000] = {parent_page, PTE_PRESENT | PTE_USER | PTE_WRITEABLE};
    files["/main"] = executable();
    page_directory_t image;
    process_control_block process{&image};
    char path[] = "/main";
    assert(parse_elf_file(path, &process) == 0x400033);
    assert(process.aux_entry == 0x400033 && process.aux_phnum == 1 && process.load_start == 0x400000);
    check_image(process, 0, files.at(path));
    assert(std::all_of(static_cast<uint8_t *>(phys_to_virt(parent_page)),
                       static_cast<uint8_t *>(phys_to_virt(parent_page)) + PAGE_SIZE,
                       [](uint8_t byte) { return byte == 0x5a; }));
    release(process);

    files["/main"] = executable(true, "/ld.so");
    files["/ld.so"] = executable(true);
    assert(parse_elf_file(path, &process) == USER_INTERP_BASE + 0x33);
    assert(process.linux_abi && process.aux_base == USER_INTERP_BASE &&
           process.aux_entry == USER_DYN_MAIN_BASE + 0x33 && process.aux_phnum == 2);
    check_image(process, USER_DYN_MAIN_BASE, files.at(path));
    check_image(process, USER_INTERP_BASE, files.at("/ld.so"));
    release(process);
    check_sparse_linux_image();

    // A large unaligned PT_LOAD must release the partial first block once,
    // then send full aligned requests. Otherwise every interior request
    // costs a partial head and tail device transfer.
    File large = executable();
    constexpr uint64_t data_offset = PAGE_SIZE + 64;
    constexpr size_t data_size = 420 * 1024 + 13;
    large.bytes.resize(data_offset + data_size);
    large.size = large.bytes.size();
    auto *large_segment = reinterpret_cast<Elf64_Phdr *>(large.bytes.data() + sizeof(Elf64_Ehdr));
    large_segment->p_offset = data_offset;
    large_segment->p_filesz = data_size;
    large_segment->p_memsz = data_size + 100;
    for (size_t i = 0; i < data_size; ++i)
        large.bytes[data_offset + i] = uint8_t(i ^ (i >> 8) ^ (i >> 16));
    files[path] = std::move(large);
    std::vector<std::pair<size_t, size_t>> reads;
    record_file_reads = &reads;
    assert(parse_elf_file(path, &process) == 0x400033);
    record_file_reads = nullptr;
    check_image(process, 0, files.at(path));
    unsigned full_reads = 0;
    for (const auto &read : reads)
    {
        if (read.second <= PAGE_SIZE || read.first + read.second == files.at(path).size) continue;
        assert(read.first % PAGE_SIZE == 0 && read.second >= 128 * 1024 && read.second % PAGE_SIZE == 0);
        ++full_reads;
    }
    assert(full_reads >= 2);
    release(process);
    assert(owned_frames.size() == 1);

    files["/main"] = executable();
    for (int *failure : {&alloc_failure, &map_failure})
    {
        *failure = 1; // Fail after inserting the first page of the new image.
        assert(int64_t(parse_elf_file(path, &process)) == -ENOMEM);
        assert(image.pages.empty() && process.vma_manager.empty() && owned_frames.size() == 1);
        assert(lazy_faults == 0); // Missing child mappings cannot fault into the parent image.
        *failure = -1;
    }
    auto *header = reinterpret_cast<Elf64_Ehdr *>(files.at(path).bytes.data());
    auto *program = reinterpret_cast<Elf64_Phdr *>(files.at(path).bytes.data() + header->e_phoff);
    program[0].p_filesz = program[0].p_memsz + 1;
    assert(int64_t(parse_elf_file(path, &process)) == -ENOEXEC && image.pages.empty());
    assert(active == &parent && interrupts_enabled && scheduler_depth == 0 && preemptions > 50);
    check_epf();
    check_epf_interpreter();
    release(caller);
    assert(owned_frames.empty());
    puts("ELF/EPF production loading, permissions, BSS, holes, malformed files and rollback passed");
}

static void put(File &file, size_t offset, uint64_t value, unsigned width)
{
    for (unsigned i = 0; i < width; ++i) file.bytes.at(offset + i) = uint8_t(value >> (8 * i));
}

static File epf_executable()
{
    File file{std::vector<uint8_t>(0x3180), 0x3180};
    std::memcpy(file.bytes.data(), "$EPF", 4);
    file.bytes[4] = 1; file.bytes[6] = 8; file.bytes[7] = 1;
    put(file, 8, EPF_EXEC, 2); put(file, 10, EPF_MACHINE_X86_64, 2);
    put(file, 12, EPF_OS_ABI_XJ380, 2); put(file, 14, EPF_XJ380_ABI_VERSION, 2);
    put(file, 20, EPF_HEADER_SIZE, 4); put(file, 32, 0x400000, 8);
    put(file, 40, 0x1000, 8); put(file, 48, 0x5000, 8); put(file, 56, 0x80, 8);
    put(file, 72, file.size, 8); put(file, 80, 3, 4);
    put(file, 92, EPF_SEGMENT_SIZE, 2); put(file, 94, EPF_SECTION_SIZE, 2); put(file, 96, 0x1000, 8);
    for (unsigned i = 0; i < 3; ++i)
    {
        size_t table = 0x80 + i * EPF_SEGMENT_SIZE;
        uint64_t length = i == 0 ? 0x680 : i == 1 ? 0x2c0 : 0x180;
        put(file, table, EPF_SEG_LOAD, 4);
        put(file, table + 4, EPF_PF_REQUIRED | EPF_PF_R | (i == 0 ? EPF_PF_X : i == 2 ? EPF_PF_W : 0), 4);
        put(file, table + 8, (i + 1) * PAGE_SIZE, 8); put(file, table + 16, (i + 1) * PAGE_SIZE, 8);
        put(file, table + 24, length, 8); put(file, table + 32, i == 2 ? 0x1800 : length, 8);
        put(file, table + 40, PAGE_SIZE, 8);
        for (uint64_t j = 0; j < length; ++j) file.bytes[(i + 1) * PAGE_SIZE + j] = uint8_t(j * 13 + i + 1);
    }
    return file;
}

static File epf_runtime_executable(bool pie)
{
    File file = epf_executable();
    file.bytes.resize(0x4100);
    file.size = file.bytes.size();
    put(file, 16, pie ? EPF_F_PIE : 0, 4); put(file, 24, EPF_FEATURE_RUNTIME_RELOC, 8);
    put(file, 32, pie ? 0 : 0x400000, 8); put(file, 48, 0x6000, 8);
    put(file, 72, file.size, 8); put(file, 80, 5, 4);
    put(file, 0x140, EPF_SEG_LOAD, 4); put(file, 0x144, EPF_PF_REQUIRED | EPF_PF_R, 4);
    put(file, 0x148, 0x4000, 8); put(file, 0x150, 0x5000, 8);
    put(file, 0x158, 0x100, 8); put(file, 0x160, 0x100, 8); put(file, 0x168, PAGE_SIZE, 8);
    put(file, 0x180, EPF_SEG_DYNAMIC, 4); put(file, 0x184, EPF_PF_REQUIRED, 4);
    put(file, 0x188, 0x4000, 8); put(file, 0x190, 0x5000, 8);
    put(file, 0x198, 64, 8); put(file, 0x1a0, 64, 8); put(file, 0x1a8, 8, 8);
    for (unsigned i = 0; i < 3; ++i)
    {
        put(file, 0x4000 + i * 16, EPF_DT_RELA_RVA + i, 4);
        put(file, 0x4004 + i * 16, EPF_DT_REQUIRED, 4);
        put(file, 0x4008 + i * 16, i == 0 ? 0x5040 : i == 1 ? 4 : EPF_RELA_SIZE, 8);
    }
    put(file, 0x4040, 0x3010, 8); put(file, 0x4048, 0x1000, 8);
    put(file, 0x4054, EPF_RELOC_RELATIVE32, 4);
    put(file, 0x4060, 0x3ffc, 8); put(file, 0x4068, 0x2000, 8);
    put(file, 0x4074, EPF_RELOC_RELATIVE64, 4);
    put(file, 0x4080, 0x3020, 8); put(file, 0x4088, uint64_t(-0x2000), 8);
    put(file, 0x4094, EPF_RELOC_RELATIVE64, 4);
    put(file, 0x40a0, ~0ULL, 8); put(file, 0x40b0, 99, 4); // NONE has no write or symbol use.
    return file;
}

static void check_epf_contents(process_control_block &process, const File &file)
{
    EpfHeader header = {};
    assert(epf_header(file.bytes.data(), file.size, &header) == 0);
    EpfRuntime runtime;
    assert(epf_runtime(file.bytes.data(), header, runtime) == 0);
    header.image_base = process.load_start;
    size_t expected_pages = 0;
    for (uint32_t i = 0; i < header.segment_count; ++i)
    {
        auto segment = epf_segment(file.bytes.data(), header, i);
        if (segment.type != EPF_SEG_LOAD) continue;
        uint64_t mapped_size = PADDING_UP(segment.mem_size, PAGE_SIZE);
        for (uint64_t offset = 0; offset < mapped_size; offset += PAGE_SIZE)
        {
            ++expected_pages;
            auto mapping = process.pagedir->pages.at(header.image_base + segment.rva + offset);
            assert(bool(mapping.flags & PTE_WRITEABLE) == bool(segment.flags & EPF_PF_W));
            assert(bool(mapping.flags & PTE_NO_EXECUTE) == !bool(segment.flags & EPF_PF_X));
            auto *data = static_cast<uint8_t *>(phys_to_virt(mapping.physical));
            for (uint64_t j = 0; j < PAGE_SIZE; ++j)
            {
                uint8_t expected = offset + j < segment.file_size ? file.bytes.at(segment.file_offset + offset + j) : 0;
                uint64_t rva = segment.rva + offset + j;
                for (uint32_t k = 0; k < runtime.count; ++k)
                {
                    const auto &relocation = runtime.writes[k];
                    if (rva < relocation.rva || rva - relocation.rva >= relocation.width) continue;
                    uint64_t value = (relocation.addend & (1ULL << 63)) ?
                                         header.image_base - (~relocation.addend + 1) :
                                         header.image_base + relocation.addend;
                    expected = uint8_t(value >> ((rva - relocation.rva) * 8));
                }
                assert(data[j] == expected);
            }
        }
    }
    assert(process.pagedir->pages.size() == expected_pages);
    assert(!process.linux_abi && !process.aux_phdr && !process.aux_phent && !process.aux_phnum && !process.aux_base);
    assert(!process.aux_execfn && !process.elf_file && process.elf_size == file.size);
    uint8_t byte = 0x5a;
    for (const auto &page : process.pagedir->pages)
    {
        assert(copy_from_user_pagedir(process.pagedir, &byte, (const void *)page.first, 1));
        assert(copy_to_user_pagedir(process.pagedir, (void *)page.first, &byte, 1) ==
               bool(page.second.flags & PTE_WRITEABLE));
    }
    // The VMA set reserves every image byte, including every unmapped hole.
    for (uint64_t rva = 0; rva < header.image_size; rva += PAGE_SIZE)
    {
        auto *range = vma_find_intersection(&process.vma_manager, header.image_base + rva,
                                          header.image_base + rva + PAGE_SIZE);
        assert(range);
        assert(bool(range->vm_flags & VMA_READ) == bool(process.pagedir->pages.count(header.image_base + rva)));
    }
}

static void check_epf()
{
    page_directory_t directory;
    process_control_block process{&directory};
    char path[] = "/epf";
    const auto good = epf_executable();
    auto accept = [&](File file, uint64_t entry)
    {
        files[path] = std::move(file);
        uint64_t actual = parse_elf_file(path, &process);
        assert(actual == (entry ? entry : process.load_start + epf_read_u64(files.at(path).bytes.data() + 40)));
        uint64_t base = process.load_start;
        if (!entry) assert(base >= 0x10000000 && base + epf_read_u64(files.at(path).bytes.data() + 48) <= 0x100000000);
        check_epf_contents(process, files.at(path));
        release(process);
        return base;
    };
    auto reject = [&](File file, int expected)
    {
        auto frames = owned_frames;
        files[path] = std::move(file);
        process.linux_abi = true; process.load_start = 0xabcdef; process.aux_entry = 0x123456;
        int64_t actual = int64_t(parse_elf_file(path, &process));
        if (actual != expected) std::fprintf(stderr, "EPF expected %d, got %lld\n", expected, (long long)actual);
        assert(actual == expected);
        assert(directory.pages.empty() && process.vma_manager.empty() && frames == owned_frames);
        assert(process.linux_abi && process.load_start == 0xabcdef && process.aux_entry == 0x123456);
    };
    accept(good, 0x401000);
    auto file = good;
    put(file, 80, 1, 4); put(file, 40, 0, 8); put(file, 48, PAGE_SIZE, 8); put(file, 0x80 + 16, 0, 8);
    accept(file, 0x400000); // Zero RVA is an entry, not the no-entry sentinel.
    file = good;
    put(file, 0xc0 + 16, 0x3000, 8); put(file, 0x100 + 16, 0x5000, 8); put(file, 48, 0x7000, 8);
    accept(file, 0x401000); // Interior holes as well as the unmapped header page.
    file = good; put(file, 0x100 + 24, 0, 8); accept(file, 0x401000); // Pure zero-fill LOAD.
    file = good;
    put(file, 80, 1, 4); put(file, 96, 0x2000, 8); put(file, 48, 0x4000, 8);
    put(file, 40, 0x2000, 8); put(file, 0x88, 0x2000, 8); put(file, 0x90, 0x2000, 8);
    put(file, 0xa8, 0x2000, 8); accept(file, 0x402000); // Layout alignment can exceed the CPU page size.

    // The same executable with a valid optional section/name table.
    file = good;
    put(file, 64, 0x140, 8); put(file, 84, 3, 4); put(file, 88, 2, 4);
    put(file, 0x180, 1, 4); put(file, 0x184, EPF_SHT_PROGBITS, 4);
    put(file, 0x188, EPF_SHF_ALLOC | EPF_SHF_EXEC, 8); put(file, 0x190, 0x1000, 8);
    put(file, 0x198, 0x1000, 8); put(file, 0x1a0, 0x680, 8); put(file, 0x1b0, PAGE_SIZE, 8);
    constexpr char names[] = "\0.text\0.shstrtab";
    put(file, 0x1c0, 7, 4); put(file, 0x1c4, EPF_SHT_STRTAB, 4);
    put(file, 0x1d8, 0x240, 8); put(file, 0x1e0, sizeof(names), 8); put(file, 0x1f0, 1, 8);
    std::memcpy(file.bytes.data() + 0x240, names, sizeof(names));
    accept(file, 0x401000);
    auto sections = file;
    put(file, 0x190, 0x2000, 8); reject(file, -ENOEXEC);
    file = sections; put(file, 0x140, 1, 1); reject(file, -ENOEXEC);
    file = sections; file.bytes[0x240 + sizeof(names) - 1] = 1; reject(file, -ENOEXEC);
    file = sections; put(file, 0x1c4, 99, 4); put(file, 88, 0, 4);
    put(file, 0x180, 0, 4); put(file, 0x1c0, 0, 4); accept(file, 0x401000);
    put(file, 0x1c8, EPF_SHF_REQUIRED, 8); reject(file, -EOPNOTSUPP);

    // Header truncation, all capability declarations, target and table bounds.
    for (unsigned length : {0u, 1u, 3u, 4u, 63u, 127u})
    {
        file = good; file.bytes.resize(length); file.size = length; reject(file, -ENOEXEC);
    }
    struct BadField { unsigned offset, width; uint64_t value; int error; };
    for (auto bad : std::vector<BadField>{
             {0, 1, 0, -ENOEXEC}, {4, 1, 2, -ENOEXEC}, {5, 1, 1, -ENOEXEC}, {6, 1, 4, -ENOEXEC},
             {7, 1, 2, -ENOEXEC}, {8, 2, EPF_REL, -EOPNOTSUPP}, {8, 2, EPF_SHARED, -EOPNOTSUPP},
             {8, 2, 99, -ENOEXEC}, {10, 2, 183, -ENOEXEC}, {12, 2, 0, -EOPNOTSUPP},
             {14, 2, 4, -EOPNOTSUPP}, {16, 4, EPF_F_PIE, -ENOEXEC}, {16, 4, 2, -ENOEXEC},
             {20, 4, 127, -ENOEXEC}, {24, 8, 1, -ENOEXEC}, {24, 8, 2, -EOPNOTSUPP},
             {24, 8, 4, -EOPNOTSUPP}, {24, 8, 8, -ENOEXEC}, {24, 8, 1ULL << 63, -EOPNOTSUPP},
             {32, 8, 0, -ENOEXEC}, {32, 8, ~0ULL - 4095, -ENOEXEC},
             {32, 8, XJ380_PRIVATE_MESSAGE_REVERT_ADDRESS, -ENOEXEC}, {32, 8, EHDR_START_ADDR, -ENOEXEC},
             {32, 8, USER_MMAP_START, -ENOEXEC}, {40, 8, EPF_NO_ENTRY, -ENOEXEC}, {40, 8, 0x2000, -ENOEXEC},
             {40, 8, 0x1680, -ENOEXEC}, {48, 8, 0, -ENOEXEC}, {48, 8, 0x6000, -ENOEXEC},
             {48, 8, EPF_MAX_IMAGE_SIZE + PAGE_SIZE, -ENOEXEC}, {56, 8, ~0ULL, -ENOEXEC},
             {56, 8, 0x81, -ENOEXEC}, {56, 8, 0, -ENOEXEC}, {64, 8, 0x140, -ENOEXEC},
             {72, 8, good.size + 1, -ENOEXEC}, {80, 4, 0, -ENOEXEC}, {80, 4, EPF_MAX_SEGMENTS + 1, -ENOEXEC},
             {84, 4, EPF_MAX_SECTIONS + 1, -ENOEXEC}, {88, 4, 1, -ENOEXEC}, {92, 2, 0, -ENOEXEC},
             {92, 2, 63, -ENOEXEC}, {94, 2, 65, -ENOEXEC}, {96, 8, 0, -ENOEXEC},
             {96, 8, 0x1800, -ENOEXEC}, {104, 4, 1, -EOPNOTSUPP}, {108, 1, 1, -ENOEXEC}})
    {
        file = good; put(file, bad.offset, bad.value, bad.width); reject(file, bad.error);
    }
    for (auto bad : std::vector<BadField>{
             {0x84, 4, EPF_PF_REQUIRED | EPF_PF_R | EPF_PF_W | EPF_PF_X, -ENOEXEC},
             {0x84, 4, EPF_PF_R | EPF_PF_X, -ENOEXEC}, {0x84, 4, EPF_PF_REQUIRED | EPF_PF_X, -ENOEXEC},
             {0x84, 4, EPF_PF_REQUIRED | EPF_PF_R | 8, -ENOEXEC}, {0x88, 8, ~0ULL, -ENOEXEC},
             {0x90, 8, ~0ULL, -ENOEXEC}, {0x98, 8, 0x1000, -ENOEXEC}, {0xa0, 8, 0, -ENOEXEC},
             {0xa0, 8, ~0ULL, -ENOEXEC}, {0xa8, 8, 0, -ENOEXEC}, {0xa8, 8, 0x800, -ENOEXEC},
             {0xb0, 8, 1, -ENOEXEC}, {0xc8, 8, 0x1000, -ENOEXEC}, {0xd0, 8, 0x1000, -ENOEXEC}})
    {
        file = good; put(file, bad.offset, bad.value, bad.width); reject(file, bad.error);
    }
    // An entry in executable zero-fill must still be rejected.
    file = good; put(file, 0xa0, 0x800, 8); put(file, 40, 0x1700, 8); reject(file, -ENOEXEC);
    for (unsigned type : {EPF_SEG_DYNAMIC, EPF_SEG_INTERP, EPF_SEG_TLS, EPF_SEG_RELRO, 99u})
    {
        file = good; put(file, 80, 4, 4); put(file, 0x140, type, 4); put(file, 0x144, EPF_PF_REQUIRED, 4);
        reject(file, type == EPF_SEG_DYNAMIC || type == EPF_SEG_INTERP || type == EPF_SEG_RELRO || type == EPF_SEG_TLS
                         ? -ENOEXEC : -EOPNOTSUPP);
        if (type == 99)
        {
            put(file, 0x144, 0, 4); accept(file, 0x401000);
        }
    }
    file = good; put(file, 80, 4, 4); put(file, 0x140, EPF_SEG_NOTE, 4); accept(file, 0x401000);
    file = good; put(file, 80, 4, 4); put(file, 0x148, 1, 8); reject(file, -ENOEXEC); // Nonzero NULL.

    // Resource limits apply before the file-buffer allocation and align-up.
    file = good; file.bytes.resize(4); file.size = EPF_MAX_FILE_SIZE + 1; reject(file, -EFBIG);
    file.size = ~0ULL; reject(file, -EFBIG);
    for (int point = 0; point < 5; ++point)
    {
        alloc_failure = point; reject(good, -ENOMEM); alloc_failure = -1;
    }
    for (int point = 0; point < 4; ++point)
    {
        map_failure = point; reject(good, -ENOMEM); map_failure = -1;
        permission_failure = point; reject(good, -ENOMEM); permission_failure = -1;
        vma_failure = point; reject(good, -ENOMEM); vma_failure = -1;
    }

    // Collisions include permissionless reservations and lazy, unmapped pages.
    auto *reserved = vma_alloc(); reserved->vm_start = 0x400000; reserved->vm_end = 0x401000;
    vma_insert(&process.vma_manager, reserved);
    files[path] = good;
    assert(int64_t(parse_elf_file(path, &process)) == -EEXIST && process.vma_manager.size() == 1);
    release(process);
    uint64_t old_page = alloc_frames(1);
    directory.pages[0x400000] = {old_page, PTE_PRESENT};
    assert(int64_t(parse_elf_file(path, &process)) == -EEXIST && directory.pages.at(0x400000).physical == old_page);
    release(process);
    mm_virtual_page_t lazy{0x400000, 1}; lock_node node{&lazy, nullptr}; lock_queue queue{false, &node};
    process.virt_queue = &queue;
    reject(good, -EEXIST);
    process.virt_queue = nullptr;
    assert(!held_locks && lazy_faults == 0);

    const auto fixed_runtime = epf_runtime_executable(false);
    const auto pie = epf_runtime_executable(true);
    accept(fixed_runtime, 0x401000);
    uint64_t first_base = accept(pie, 0), second_base = accept(pie, 0);
    assert(first_base != second_base);
    file = good; put(file, 16, EPF_F_PIE, 4); put(file, 32, 0, 8);
    accept(file, 0); // Position-independent code can need no runtime relocations.
    file = pie; put(file, 0xe8, 0x2000, 8);
    assert(accept(file, 0) % 0x2000 == 0); // Strongest individual LOAD alignment wins.
    entropy_available = false;
    reject(pie, -EOPNOTSUPP);
    accept(fixed_runtime, 0x401000); // Fixed images have no entropy dependency.
    entropy_available = true;

    for (auto bad : std::vector<BadField>{
             {0x184, 4, 0, -ENOEXEC}, {0x188, 8, 0x4008, -ENOEXEC}, {0x190, 8, 0x4000, -ENOEXEC},
             {0x198, 8, 63, -ENOEXEC}, {0x4000, 4, 99, -EOPNOTSUPP}, {0x4004, 4, 2, -ENOEXEC},
             {0x4008, 8, ~0ULL, -ENOEXEC}, {0x4008, 8, 0x4000, -ENOEXEC},
             {0x4018, 8, EPF_MAX_RELOCATIONS + 1, -ENOEXEC}, {0x4020, 4, EPF_DT_RELACNT, -ENOEXEC},
             {0x4028, 8, 24, -ENOEXEC}, {0x4030, 4, 99, -ENOEXEC}, {0x4034, 4, 1, -ENOEXEC},
             {0x4038, 8, 1, -ENOEXEC}, {0x4040, 8, 0x1000, -ENOEXEC}, {0x4040, 8, 0x2000, -ENOEXEC},
             {0x4040, 8, 0x47fd, -ENOEXEC}, {0x4040, 8, 0x5ffe, -ENOEXEC},
             {0x4048, 8, 0xffffffff, -ENOEXEC}, {0x4048, 8, 1ULL << 63, -ENOEXEC},
             {0x4050, 4, 1, -ENOEXEC}, {0x4054, 4, 1, -EOPNOTSUPP}, {0x4058, 8, 1, -ENOEXEC},
             {0x4060, 8, 0x3012, -ENOEXEC}, {24, 8, 0, -ENOEXEC}})
    {
        file = fixed_runtime; put(file, bad.offset, bad.value, bad.width); reject(file, bad.error);
    }
    file = pie; put(file, 0x4048, 0xffffffff, 8); reject(file, -ENOEXEC); // No representable PIE base.
    file = fixed_runtime; put(file, 0x4048, 0xffffffff - 0x400000, 8); accept(file, 0x401000);
    file = fixed_runtime; put(file, 0x4048, uint64_t(-0x400000), 8); accept(file, 0x401000);
    file = fixed_runtime; put(file, 0x4040, 0x3ffe, 8); put(file, 0x4060, 0x3060, 8); accept(file, 0x401000);
    file = fixed_runtime;
    put(file, 80, 6, 4); put(file, 0x120, 0x1000, 8);
    std::memmove(file.bytes.data() + 0x180, file.bytes.data() + 0x140, 128);
    std::memset(file.bytes.data() + 0x140, 0, 64);
    put(file, 0x140, EPF_SEG_LOAD, 4); put(file, 0x144, EPF_PF_REQUIRED | EPF_PF_R | EPF_PF_W, 4);
    put(file, 0x150, 0x4000, 8); put(file, 0x160, 0x800, 8); put(file, 0x168, PAGE_SIZE, 8);
    accept(file, 0x401000); // A scalar can also span adjacent writable LOADs.
    auto adjacent = file;
    put(file, 0x144, EPF_PF_REQUIRED | EPF_PF_R, 4); reject(file, -ENOEXEC);
    file = adjacent; put(file, 0x120, 0xfff, 8); reject(file, -ENOEXEC); // A one-byte semantic gap is forbidden.
    file = fixed_runtime;
    put(file, 80, 6, 4);
    std::memcpy(file.bytes.data() + 0x1c0, file.bytes.data() + 0x180, 64);
    reject(file, -ENOEXEC);

    // Unknown optional tags can be skipped; known binding/lifecycle tags cannot.
    file = fixed_runtime;
    std::memmove(file.bytes.data() + 0x4080, file.bytes.data() + 0x4040, 128);
    std::memset(file.bytes.data() + 0x4040, 0, 64);
    put(file, 0x4008, 0x5080, 8); put(file, 0x198, 128, 8); put(file, 0x1a0, 128, 8);
    put(file, 0x4030, 99, 4); accept(file, 0x401000);
    put(file, 0x4034, EPF_DT_REQUIRED, 4); reject(file, -EOPNOTSUPP);
    put(file, 0x4030, 1, 4); put(file, 0x4034, 0, 4); reject(file, -EOPNOTSUPP);

    // Runtime metadata in writable LOADs is still protected against relocation.
    file = fixed_runtime;
    put(file, 0x144, EPF_PF_REQUIRED | EPF_PF_R | EPF_PF_W, 4);
    put(file, 0x4040, 0x5000, 8); reject(file, -ENOEXEC);
    put(file, 0x4040, 0x5040, 8); reject(file, -ENOEXEC);

    // Exercise odd-sized reverse order heapsort and BSS write destinations.
    file = fixed_runtime;
    constexpr unsigned records = 257;
    file.bytes.resize(0x4040 + records * 32); file.size = file.bytes.size();
    put(file, 72, file.size, 8); put(file, 48, 0x8000, 8);
    put(file, 0x158, 64 + records * 32, 8); put(file, 0x160, 64 + records * 32, 8);
    put(file, 0x4018, records, 8);
    for (unsigned i = 0; i < records; ++i)
    {
        unsigned index = records - i - 1;
        std::memset(file.bytes.data() + 0x4040 + i * 32, 0, 32);
        put(file, 0x4040 + i * 32, 0x3000 + index * 8, 8);
        put(file, 0x4048 + i * 32, 0x2000 + index, 8);
        put(file, 0x4054 + i * 32, EPF_RELOC_RELATIVE64, 4);
    }
    accept(file, 0x401000);
    for (int point = 0; point < 6; ++point)
    {
        alloc_failure = point; reject(fixed_runtime, -ENOMEM); alloc_failure = -1;
    }
    for (int point = 0; point < 5; ++point)
    {
        map_failure = point; reject(fixed_runtime, -ENOMEM); map_failure = -1;
        permission_failure = point; reject(fixed_runtime, -ENOMEM); permission_failure = -1;
    }

    random_value = 0;
    reserved = vma_alloc(); reserved->vm_start = 0x10000000; reserved->vm_end = 0x10006000;
    vma_insert(&process.vma_manager, reserved);
    assert(accept(pie, 0) == 0x10006000);
    random_value = 0;
    reserved = vma_alloc(); reserved->vm_start = 0x10000000; reserved->vm_end = 0x10100000;
    vma_insert(&process.vma_manager, reserved);
    files[path] = pie;
    auto frames_before = owned_frames;
    assert(int64_t(parse_elf_file(path, &process)) == -EEXIST);
    assert(owned_frames == frames_before && process.vma_manager.size() == 1 && directory.pages.empty());
    release(process);
}

static void check_epf_interpreter()
{
    page_directory_t directory;
    process_control_block process{&directory};
    char path[] = "/epf-dynamic";
    File main = epf_runtime_executable(false);
    uint64_t path_offset = main.bytes.size();
    main.bytes.insert(main.bytes.end(), EPF_INTERPRETER_PATH, EPF_INTERPRETER_PATH + sizeof(EPF_INTERPRETER_PATH));
    main.size = main.bytes.size();
    put(main, 72, main.size, 8); put(main, 80, 6, 4);
    put(main, 24, EPF_FEATURE_RUNTIME_RELOC | EPF_FEATURE_DYNAMIC_LINK, 8);
    put(main, 0x1c0, EPF_SEG_INTERP, 4); put(main, 0x1c4, EPF_PF_REQUIRED, 4);
    put(main, 0x1c8, path_offset, 8); put(main, 0x1d8, sizeof(EPF_INTERPRETER_PATH), 8);
    put(main, 0x1e0, sizeof(EPF_INTERPRETER_PATH), 8); put(main, 0x1e8, 1, 8);
    File interpreter = epf_executable(); put(interpreter, 32, 0x60000000, 8);
    files[path] = main;
    files[EPF_INTERPRETER_PATH] = interpreter;
    assert(parse_elf_file(path, &process) == 0x60001000);
    assert(process.aux_entry == 0x401000 && process.aux_base == 0x60000000 && !process.linux_abi);
    assert(process.aux_phdr == EPF_HANDOFF_ADDRESS && process.aux_phent == 64 && process.aux_phnum == 6);
    auto read = [&](uint64_t address, unsigned size)
    {
        uint64_t result = 0;
        for (unsigned byte = 0; byte < size; ++byte)
            result |= uint64_t(*static_cast<uint8_t *>(phys_to_virt(translate_address(&directory, address + byte))))
                      << (8 * byte);
        return result;
    };
    // Kernel must not relocate the interpreted main; its interpreter is the
    // sole owner of all main-image runtime relocations.
    assert(read(0x403010, 4) == epf_read_u32(main.bytes.data() + 0x3010));
    assert(read(EPF_HANDOFF_ADDRESS, 8) == EPF_HANDOFF_MAGIC);
    assert(read(EPF_HANDOFF_ADDRESS + 16, 8) == 0x400000);
    assert(read(EPF_HANDOFF_ADDRESS + 40, 8) == 6);
    assert((directory.pages.at(EPF_HANDOFF_ADDRESS).flags & (PTE_WRITEABLE | PTE_NO_EXECUTE)) == PTE_NO_EXECUTE);
    release(process);

    auto reject = [&](int expected)
    {
        process.load_start = 0x123456; process.aux_entry = 0xabcdef; process.aux_phdr = 0x987654;
        auto frames = owned_frames;
        assert(int64_t(parse_elf_file(path, &process)) == expected);
        assert(directory.pages.empty() && process.vma_manager.empty() && frames == owned_frames);
        assert(process.load_start == 0x123456 && process.aux_entry == 0xabcdef && process.aux_phdr == 0x987654);
    };
    for (unsigned main_abi : {1u, 2u, 3u})
        for (unsigned interp_abi : {1u, 2u, 3u})
        {
            files[path] = main; put(files[path], 14, main_abi, 2);
            files[EPF_INTERPRETER_PATH] = interpreter;
            put(files[EPF_INTERPRETER_PATH], 14, interp_abi, 2);
            if (interp_abi < main_abi) reject(-EOPNOTSUPP);
            else
            {
                assert(parse_elf_file(path, &process) == 0x60001000);
                release(process);
            }
        }
    files[path] = main;
    files.erase(EPF_INTERPRETER_PATH); reject(-ENOENT);
    files[EPF_INTERPRETER_PATH] = main; reject(-ENOEXEC); // Nested INTERP.
    files[EPF_INTERPRETER_PATH] = interpreter;
    put(files[EPF_INTERPRETER_PATH], 32, 0x400000, 8); reject(-EEXIST);
    files[EPF_INTERPRETER_PATH] = interpreter;
    for (int point = 0; point < 12; ++point)
    {
        alloc_failure = point; reject(-ENOMEM); alloc_failure = -1;
    }
    for (int point = 0; point < 10; ++point)
    {
        map_failure = point; reject(-ENOMEM); map_failure = -1;
        vma_failure = point; reject(-ENOMEM); vma_failure = -1;
    }
    for (int point = 0; point < 9; ++point)
    {
        permission_failure = point; reject(-ENOMEM); permission_failure = -1;
    }
    files[path] = main; put(files[path], 0x1c8, ~0ULL, 8); reject(-ENOEXEC);
    files[path] = main; put(files[path], 24, 1, 8); reject(-EOPNOTSUPP);
    files[path] = main; files[path].bytes[path_offset + 1] = 0; reject(-ENOEXEC);
    files[path] = main; files[path].bytes[path_offset] = 'x'; reject(-ENOEXEC);

    // Kernel-owned static runtime RELRO is applied after relocation, to both
    // the PTEs and split VMA permissions. The region includes the tail page.
    File relro = epf_runtime_executable(false);
    put(relro, 80, 6, 4); put(relro, 24, EPF_FEATURE_RUNTIME_RELOC | EPF_FEATURE_RELRO, 8);
    put(relro, 0x1c0, EPF_SEG_RELRO, 4); put(relro, 0x1c4, EPF_PF_REQUIRED, 4);
    put(relro, 0x1d0, 0x3000, 8); put(relro, 0x1e0, 0x2000, 8); put(relro, 0x1e8, PAGE_SIZE, 8);
    files[path] = relro;
    assert(parse_elf_file(path, &process) == 0x401000);
    assert(read(0x403010, 4) == 0x401000 && read(0x403ffc, 8) == 0x402000);
    for (uint64_t page : {0x403000ULL, 0x404000ULL})
    {
        assert(!(directory.pages.at(page).flags & PTE_WRITEABLE));
        auto *vma = vma_find_intersection(&process.vma_manager, page, page + PAGE_SIZE);
        assert(vma && !(vma->vm_flags & VMA_WRITE));
    }
    release(process);
    for (auto mutation : std::vector<std::pair<unsigned, uint64_t>>{
            {0x1d0, 0x3001}, {0x1d0, 0x1000}, {0x1e0, 0x1001}, {0x1e0, 0x3000}, {24, 1}})
    {
        files[path] = relro; put(files[path], mutation.first, mutation.second, 8); reject(-ENOEXEC);
    }
    File tls_main = main;
    put(files[EPF_INTERPRETER_PATH], 14, 3, 2);
    put(tls_main, 80, 7, 4); put(tls_main, 24, 7, 8); put(tls_main, 14, 2, 2);
    put(tls_main, 0x200, EPF_SEG_TLS, 4); put(tls_main, 0x204, EPF_PF_REQUIRED, 4);
    put(tls_main, 0x220, 65536, 8); put(tls_main, 0x228, 256, 8);
    files[path] = tls_main;
    assert(parse_elf_file(path, &process) == 0x60001000);
    assert(read(EPF_HANDOFF_ADDRESS + 48, 8) == 7 && process.aux_phnum == 7);
    assert(!directory.pages.count(0x400000 + 65536)); // TLS BSS is per-thread storage, not a LOAD.
    release(process);
    for (auto mutation : std::vector<std::pair<unsigned, uint64_t>>{
             {0x208, 1}, {0x210, 1}, {0x220, 0}, {0x220, EPF_MAX_TLS_MODULE + 1}, {0x228, 3}, {24, 3}})
    {
        files[path] = tls_main; put(files[path], mutation.first, mutation.second, 8); reject(-ENOEXEC);
    }
    put(tls_main, 0x208, 0x3000, 8); put(tls_main, 0x210, 0x3000, 8); put(tls_main, 0x218, 32, 8);
    files[path] = tls_main;
    assert(parse_elf_file(path, &process) == 0x60001000);
    release(process);
    files[path] = tls_main; put(files[path], 0x208, 0x3008, 8); reject(-ENOEXEC);
    files[path] = tls_main; put(files[path], 80, 8, 4);
    std::memcpy(files[path].bytes.data() + 0x240, files[path].bytes.data() + 0x200, 64);
    reject(-ENOEXEC);
    files.erase(EPF_INTERPRETER_PATH);
}
