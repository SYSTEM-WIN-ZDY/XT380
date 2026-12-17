"""Exercise real bootstrap clone/quiescent free ownership and lock boundaries."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class PageDirectoryLifetimeTests(unittest.TestCase):
    def test_bootstrap_copy_and_quiescent_reclamation(self):
        source = (ROOT / "OpenXJ380/kernel/memory/page.cpp").read_text()
        start = source.index("static void free_failed_page_table_copy(")
        end = source.index("\nvoid unmap_page(", start)
        production = source[start:end]
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>
constexpr uint64_t PAGE_SIZE = 4096;
constexpr uint64_t PTE_PRESENT = 1, PTE_WRITEABLE = 2, PTE_USER = 4;
constexpr uint64_t PTE_HUGE = 128, PTE_SHARED_FRAME = 512, PTE_FRAME_ALLOCATED = 1ULL << 62;
constexpr uint64_t PTE_PRIVATE_IMAGE = 1ULL << 10;
constexpr uint64_t PTE_ADDR_MASK = 0x000ffffffffff000ULL;
struct page_table_entry_t { uint64_t value; };
struct page_table_t { page_table_entry_t entries[512]; };
struct page_directory_t { page_table_t *table; };
struct spin_t { bool locked; };
static spin_t page_lock{};
static page_directory_t kernel_page_dir{};
static unsigned lock_depth, locks, maximum_lock_depth, frames_attempted, copies;
static unsigned allocation_lock, free_lock;
static int frame_failure = -1;
static bool descriptor_failure;
static bool shared_retain_failure;
static page_directory_t *detached_directory;
static std::map<uint64_t, void *> frames;
static std::map<uint64_t, unsigned> shared_frames;
static void spin_lock(spin_t *lock)
{
    assert(lock == &page_lock && !lock->locked && lock_depth == 0);
    lock->locked = true;
    ++locks;
    maximum_lock_depth = ++lock_depth;
}
static void spin_unlock(spin_t *lock)
{
    assert(lock == &page_lock && lock->locked && lock_depth == 1);
    lock->locked = false;
    --lock_depth;
}
static uint64_t alloc_frames(size_t count)
{
    assert(count == 1 && lock_depth == allocation_lock);
    ++frames_attempted;
    if (frame_failure == 0) return 0;
    if (frame_failure > 0) --frame_failure;
    void *memory = nullptr;
    assert(posix_memalign(&memory, PAGE_SIZE, PAGE_SIZE) == 0);
    auto physical = reinterpret_cast<uint64_t>(memory);
    assert((physical & PTE_ADDR_MASK) == physical);
    assert(frames.emplace(physical, memory).second);
    return physical;
}
static void free_frame(uint64_t physical)
{
    assert(lock_depth == free_lock);
    if (detached_directory) assert(detached_directory->table == nullptr);
    auto found = frames.find(physical);
    assert(found != frames.end());
    std::free(found->second);
    frames.erase(found);
}
static void *phys_to_virt(uint64_t physical) { return reinterpret_cast<void *>(physical); }
static uint64_t virt_to_phys(uint64_t address) { return address; }
static bool shared_frame_retain(uint64_t physical)
{
    auto found = shared_frames.find(physical);
    if (shared_retain_failure || found == shared_frames.end()) return false;
    ++found->second;
    return true;
}
static void shared_frame_release(uint64_t physical)
{
    auto found = shared_frames.find(physical);
    assert(found != shared_frames.end() && found->second > 1);
    --found->second;
}
static uint64_t scheduler_disable_depth() { return 0; }
static bool vfork_defer_directory_free(page_directory_t *) { return false; }
static void page_table_clear(page_table_t *table)
{
    assert(lock_depth == allocation_lock);
    std::memset(table, 0, PAGE_SIZE);
}
static void *tracked_malloc(size_t bytes)
{
    assert(lock_depth == allocation_lock && bytes == sizeof(page_directory_t));
    if (descriptor_failure) return nullptr;
    return std::malloc(bytes);
}
static void tracked_free(void *pointer)
{
    assert(lock_depth == free_lock);
    if (detached_directory) assert(detached_directory->table == nullptr);
    std::free(pointer);
}
static void *tracked_memcpy(void *to, const void *from, size_t bytes)
{
    if (bytes == PAGE_SIZE / 2) assert(lock_depth == 1);
    else assert(bytes == PAGE_SIZE && lock_depth == allocation_lock);
    ++copies;
    return std::memcpy(to, from, bytes);
}
#define malloc tracked_malloc
#define free tracked_free
#define memcpy tracked_memcpy
''' + production + r'''
#undef malloc
#undef free
#undef memcpy
static page_table_t *new_table()
{
    auto *table = static_cast<page_table_t *>(phys_to_virt(alloc_frames(1)));
    page_table_clear(table);
    return table;
}
static uint64_t physical(page_table_t *table) { return reinterpret_cast<uint64_t>(table); }
static page_table_t *next(page_table_t *table, unsigned index)
{
    return static_cast<page_table_t *>(phys_to_virt(table->entries[index].value & PTE_ADDR_MASK));
}
static void release(page_directory_t *directory)
{
    detached_directory = directory;
    free_page_directory(directory);
    detached_directory = nullptr;
    assert(lock_depth == 0);
}
int main()
{
    auto *root = new_table();
    auto *pdpt = new_table();
    auto *pd = new_table();
    auto *pt = new_table();
    auto first = alloc_frames(1), second = alloc_frames(1), huge = alloc_frames(1), borrowed = alloc_frames(1);
    auto shared = alloc_frames(1);
    shared_frames.emplace(shared, 1);
    auto *upper = new_table();
    constexpr uint64_t flags = PTE_PRESENT | PTE_WRITEABLE | PTE_USER;
    root->entries[0].value = physical(pdpt) | flags;
    root->entries[256].value = physical(upper) | PTE_PRESENT;
    root->entries[511].value = physical(upper) | PTE_PRESENT;
    pdpt->entries[0].value = physical(pd) | flags;
    pd->entries[0].value = physical(pt) | flags;
    pd->entries[1].value = huge | flags | PTE_HUGE | PTE_FRAME_ALLOCATED;
    pt->entries[1].value = shared | flags | PTE_SHARED_FRAME;
    pt->entries[2].value = first | flags | PTE_FRAME_ALLOCATED;
    pt->entries[3].value = second | flags; // Every ordinary source leaf is copied privately.
    pt->entries[4].value = huge | flags | PTE_HUGE;
    pt->entries[5].value = borrowed | flags | PTE_HUGE; // Existing special-leaf sharing is preserved.
    std::memset(phys_to_virt(first), 0x3a, PAGE_SIZE);
    std::memset(phys_to_virt(second), 0x7c, PAGE_SIZE);
    kernel_page_dir.table = root;
    const auto source_count = frames.size();

    descriptor_failure = true;
    auto before = frames_attempted;
    assert(clone_page_directory(&kernel_page_dir, false) == nullptr);
    assert(frames_attempted == before && lock_depth == 0);
    descriptor_failure = false;

    // Fail each distinct table/data allocation. No partially constructed tree
    // escapes and neither the original leaves nor borrowed huge mappings free.
    for (int failed = 0; failed != 6; ++failed)
    {
        frame_failure = failed;
        pt->entries[3].value |= PTE_FRAME_ALLOCATED;
        auto *copy = clone_page_directory(&kernel_page_dir, false);
        assert(copy == nullptr && lock_depth == 0 && frames.size() == source_count);
        assert(frames.count(first) && frames.count(second) && frames.count(huge) && frames.count(borrowed));
    }
    shared_retain_failure = true;
    assert(clone_page_directory(&kernel_page_dir, false) == nullptr);
    assert(frames.size() == source_count && shared_frames.at(shared) == 1 && lock_depth == 0);
    shared_retain_failure = false;
    frame_failure = -1;
    pt->entries[3].value &= ~PTE_FRAME_ALLOCATED;
    kernel_page_dir.table = nullptr;
    assert(clone_page_directory(&kernel_page_dir, false) == nullptr);
    assert(frames.size() == source_count && lock_depth == 0);
    kernel_page_dir.table = root;
    auto *copy = clone_page_directory(&kernel_page_dir, false);
    assert(copy && copy->table != root && frames.size() == source_count + 6);
    assert(copy->table->entries[256].value == root->entries[256].value);
    assert(copy->table->entries[511].value == root->entries[511].value);
    auto *copy_pd = next(next(copy->table, 0), 0);
    auto *copy_pt = next(copy_pd, 0);
    assert(copy_pd->entries[1].value == pd->entries[1].value);
    assert(copy_pt->entries[1].value == pt->entries[1].value && shared_frames.at(shared) == 2);
    assert(copy_pt->entries[5].value == pt->entries[5].value);
    for (unsigned i : {2u, 3u})
    {
        const auto original = pt->entries[i].value & PTE_ADDR_MASK;
        const auto cloned = copy_pt->entries[i].value & PTE_ADDR_MASK;
        assert(original != cloned && (copy_pt->entries[i].value & PTE_FRAME_ALLOCATED));
        assert(std::memcmp(phys_to_virt(original), phys_to_virt(cloned), PAGE_SIZE) == 0);
    }
    release(copy);
    assert(frames.size() == source_count && frames.count(physical(upper)) && frames.count(huge));
    assert(shared_frames.at(shared) == 1);

    // Exercise the actual live-process fork path. A renderer inherits both
    // the sealed executable and a retained PROT_NONE leaf without copying.
    // The writeable data leaf must still be private to each descendant.
    auto text = alloc_frames(1), hidden = alloc_frames(1);
    shared_frames.emplace(text, 1);
    shared_frames.emplace(hidden, 1);
    pt->entries[6].value = text | PTE_PRESENT | PTE_USER | PTE_SHARED_FRAME | PTE_PRIVATE_IMAGE;
    pt->entries[7].value = hidden | PTE_USER | PTE_SHARED_FRAME | PTE_PRIVATE_IMAGE;
    page_directory_t live{root};
    auto *child = clone_pinned_user_directory(&live);
    assert(child && frames.size() == source_count + 2 + 6);
    auto *grandchild = clone_pinned_user_directory(child);
    assert(grandchild && frames.size() == source_count + 2 + 12);
    auto *descendant = next(next(next(grandchild->table, 0), 0), 0);
    for (unsigned i : {6u, 7u}) assert(descendant->entries[i].value == pt->entries[i].value);
    assert(shared_frames.at(text) == 3 && shared_frames.at(hidden) == 3);
    auto data = descendant->entries[2].value & PTE_ADDR_MASK;
    *static_cast<uint8_t *>(phys_to_virt(data)) = 0;
    assert(*static_cast<uint8_t *>(phys_to_virt(first)) == 0x3a);
    release(child);
    release(grandchild);
    assert(shared_frames.at(text) == 1 && shared_frames.at(hidden) == 1);
    pt->entries[6].value = pt->entries[7].value = 0;
    shared_frames.erase(text);
    shared_frames.erase(hidden);
    free_frame(text);
    free_frame(hidden);
    assert(frames.size() == source_count);

    // Freeing an unowned ordinary leaf never transfers its backing ownership.
    auto *unowned_root = new_table();
    auto *unowned_l3 = new_table();
    auto *unowned_l2 = new_table();
    auto *unowned_l1 = new_table();
    unowned_root->entries[0].value = physical(unowned_l3) | flags;
    unowned_l3->entries[0].value = physical(unowned_l2) | flags;
    unowned_l2->entries[0].value = physical(unowned_l1) | flags;
    unowned_l1->entries[0].value = second | flags;
    auto *unowned = static_cast<page_directory_t *>(std::malloc(sizeof(page_directory_t)));
    unowned->table = unowned_root;
    release(unowned);
    assert(frames.size() == source_count && frames.count(second));

    // The live-process/fork and all-copy protocols remain under the old lock.
    page_directory_t missing{nullptr};
    allocation_lock = free_lock = 1;
    assert(clone_page_directory(&missing, false) == nullptr && lock_depth == 0);
    free_lock = 0;
    page_directory_t legacy{root};
    copy = clone_page_directory(&legacy, false);
    allocation_lock = 0;
    assert(copy && lock_depth == 0);
    release(copy);
    assert(frames.size() == source_count);
    auto *empty = new_table();
    page_directory_t all_source{empty};
    allocation_lock = 1;
    copy = clone_page_directory(&all_source, true);
    allocation_lock = 0;
    assert(copy && lock_depth == 0);
    release(copy);
    free_frame(physical(empty));
    assert(frames.size() == source_count);

    free_page_directory(nullptr);
    assert(lock_depth == 0 && locks > 0 && maximum_lock_depth == 1 && copies > 0);
    for (const auto &frame : frames) std::free(frame.second);
    frames.clear();
    shared_frames.clear();
    std::puts("Bootstrap clone and detached directory free ownership/lock boundaries PASS");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-page-directory-") as temporary:
            work = Path(temporary)
            (work / "pages.cpp").write_text(harness)
            executable = work / "pages"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fno-pie", "-no-pie", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            str(work / "pages.cpp"), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=10,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
