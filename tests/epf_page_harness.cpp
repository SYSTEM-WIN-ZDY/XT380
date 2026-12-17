// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <utility>
#include <vector>
#include "../OpenXJ380/include/mm/tlb.h"
#include "image_flag.inc"

constexpr uint64_t PAGE_SIZE = 4096, ENTRY_MASK = 511, PAGE_MASK = ~(PAGE_SIZE - 1);
constexpr uint64_t PTE_PRESENT = 1, PTE_WRITEABLE = 2, PTE_USER = 4, PTE_HUGE = 128;
constexpr uint64_t PTE_SHARED_FRAME = 1ULL << 9;
constexpr uint64_t PTE_NO_EXECUTE = 1ULL << 63, PTE_FRAME_ALLOCATED = 1ULL << 62;
constexpr uint64_t PTE_ADDR_MASK = 0x000ffffffffff000ULL;
struct page_table_entry_t { uint64_t value; };
struct page_table_t { page_table_entry_t entries[512]; };
struct page_directory_t { page_table_t *table; };
static page_directory_t kernel_page_dir{};
static std::map<uint64_t, uint64_t> frames;
static int fail_after = -1;
static unsigned tlb_flushes;
static page_table_t *rollback_root;
static size_t rollback_frame_count;

struct Change
{
    uint64_t before, after;
    bool acknowledged = false, released = false;
};
using Requests = std::vector<std::pair<uint64_t, uint32_t>>;
static Requests requests;
static std::map<uint64_t, Change> changes;
static page_directory_t *watched;
static int fail_adopt_after = -1;
static std::map<uint64_t, unsigned> shared_refs;
static std::map<uint64_t, uint64_t> image_addresses, acknowledged_leaves;
static bool watching_image;

static uint64_t leaf(uint64_t address)
{
    page_table_t *table = watched->table;
    for (unsigned shift : {39u, 30u, 21u})
    {
        uint64_t entry = table->entries[(address >> shift) & ENTRY_MASK].value;
        assert((entry & (PTE_PRESENT | PTE_HUGE)) == PTE_PRESENT);
        table = reinterpret_cast<page_table_t *>(entry & PTE_ADDR_MASK);
    }
    return table->entries[(address >> 12) & ENTRY_MASK].value;
}

static bool check_user_overflow(uint64_t address, uint64_t size)
{
    return address >= (1ULL << 47) || size > (1ULL << 47) - address;
}

static uint64_t alloc_frames(uint64_t count)
{
    if (fail_after == 0) return 0;
    if (fail_after > 0) --fail_after;
    auto physical = reinterpret_cast<uint64_t>(std::aligned_alloc(PAGE_SIZE, count * PAGE_SIZE));
    assert(physical && !(physical & ~PTE_ADDR_MASK));
    std::memset(reinterpret_cast<void *>(physical), 0xa5, count * PAGE_SIZE);
    frames[physical] = count;
    return physical;
}

static void free_frames(uint64_t physical, uint64_t count)
{
    assert(!rollback_root); // The rollback shootdown must complete before table reclamation.
    assert(frames.at(physical) == count && frames.erase(physical) == 1);
    std::free(reinterpret_cast<void *>(physical));
}

static void observe_release(uint64_t physical, uint64_t owner)
{
    if (!watched || watching_image) return;
    for (auto &[address, change] : changes)
    {
        if ((change.before & PTE_ADDR_MASK) != physical) continue;
        assert((change.before & owner) && !change.after && !leaf(address));
        assert(change.acknowledged && !change.released);
        change.released = true;
        return;
    }
    assert(false && "unexpected frame release");
}

static void free_frame(uint64_t physical)
{
    observe_release(physical, PTE_FRAME_ALLOCATED);
    free_frames(physical, 1);
}

static bool shared_frame_adopt(uint64_t physical)
{
    assert(frames.at(physical) == 1 && !shared_refs.count(physical));
    if (fail_adopt_after == 0) return false;
    if (fail_adopt_after > 0) --fail_adopt_after;
    shared_refs.emplace(physical, 1);
    return true;
}

static void shared_frame_release(uint64_t physical)
{
    if (shared_refs.count(physical))
    {
        if (watching_image)
        {
            // A replaced leaf must still have its old protection at the
            // acknowledgment, including non-present PROT_NONE mappings.
            uint64_t at = image_addresses.at(physical);
            uint64_t replacement = leaf(at);
            assert(acknowledged_leaves.at(at) == replacement);
            if (replacement)
            {
                assert((replacement & PTE_ADDR_MASK) != physical);
                assert(replacement & PTE_FRAME_ALLOCATED);
                assert(!(replacement & (PTE_WRITEABLE | PTE_SHARED_FRAME | PTE_PRIVATE_IMAGE)));
                assert(!memcmp(reinterpret_cast<void *>(physical),
                               reinterpret_cast<void *>(replacement & PTE_ADDR_MASK), PAGE_SIZE));
            }
            image_addresses.erase(physical);
        }
        if (!--shared_refs.at(physical))
        {
            shared_refs.erase(physical);
            free_frames(physical, 1);
        }
        return;
    }
    // The external backing object keeps its own reference after unmap.
    assert(watched && frames.count(physical));
    observe_release(physical, PTE_SHARED_FRAME);
}

static void *phys_to_virt(uint64_t physical)
{
    return reinterpret_cast<void *>(physical);
}

static void flush_tlb(uint64_t)
{
    ++tlb_flushes;
}

void tlb_invalidate_user_range(uint64_t address, uint32_t pages)
{
    assert(!(address & (PAGE_SIZE - 1)) && pages && pages <= TLB_BATCH_PAGES);
    requests.emplace_back(address, pages);
    if (rollback_root)
    {
        assert(pages == 1 && frames.size() == rollback_frame_count);
        for (auto entry : rollback_root->entries) assert(entry.value == 0);
        rollback_root = nullptr;
    }
    if (!watched) return;
    for (uint32_t i = 0; i < pages; ++i)
    {
        uint64_t at = address + i * PAGE_SIZE;
        if (watching_image)
        {
            acknowledged_leaves[at] = leaf(at);
            continue;
        }
        auto &change = changes.at(at);
        assert(!change.acknowledged && !change.released && leaf(at) == change.after);
        assert(frames.count(change.before & PTE_ADDR_MASK));
        change.acknowledged = true;
    }
}

void tlb_invalidate_user_page(uint64_t address)
{
    tlb_invalidate_user_range(address, 1);
}

static void invalidate_page_translation(page_directory_t *directory, uint64_t address)
{
    if (directory != &kernel_page_dir && address < (1ULL << 47)) tlb_invalidate_user_page(address);
    else flush_tlb(address);
}

#include "production.inc"

static void release(page_table_t *table, unsigned level)
{
    for (auto entry : table->entries)
    {
        if (!(entry.value & PTE_PRESENT)) continue;
        assert(!(entry.value & PTE_HUGE));
        uint64_t physical = entry.value & PTE_ADDR_MASK;
        if (level > 1) release(static_cast<page_table_t *>(phys_to_virt(physical)), level - 1);
        else if (entry.value & PTE_FRAME_ALLOCATED) free_frames(physical, 1);
    }
    free_frames(reinterpret_cast<uint64_t>(table), 1);
}

static void check_sparse_ranges()
{
    static_assert(TLB_BATCH_PAGES == 64);
    constexpr uint64_t boundary = 2ULL << 20, start = boundary - 17 * PAGE_SIZE;
    constexpr uint64_t gap = boundary + 131 * PAGE_SIZE, isolated = gap + PAGE_SIZE;
    constexpr uint64_t distant = 4ULL << 40, end = distant + 2 * PAGE_SIZE;
    constexpr uint64_t writable = PTE_USER | PTE_PRESENT | PTE_WRITEABLE | PTE_NO_EXECUTE;
    constexpr uint64_t executable = PTE_USER | PTE_PRESENT;
    auto *table = static_cast<page_table_t *>(phys_to_virt(alloc_frames(1)));
    page_table_clear(table);
    page_directory_t directory{table};
    watched = &directory;
    auto map = [&](uint64_t address, uint64_t owner)
    {
        uint64_t frame = alloc_frames(1);
        assert(page_map_new_user_page(&directory, address, frame, writable | owner));
        return frame;
    };
    uint64_t left = map(start - PAGE_SIZE, PTE_FRAME_ALLOCATED);
    uint64_t right = map(end, PTE_FRAME_ALLOCATED);
    std::vector<uint64_t> addresses;
    for (uint64_t at = start; at < gap; at += PAGE_SIZE) addresses.push_back(at);
    addresses.insert(addresses.end(), {isolated, distant, distant + PAGE_SIZE});
    std::vector<uint64_t> shared;
    for (uint64_t at : addresses)
    {
        if (at == boundary || at == boundary + 64 * PAGE_SIZE || at == distant)
            shared.push_back(map(at, PTE_SHARED_FRAME));
        else map(at, PTE_FRAME_ALLOCATED);
    }
    const Requests expected = {{start, 17}, {boundary, 64}, {boundary + 64 * PAGE_SIZE, 64},
                               {boundary + 128 * PAGE_SIZE, 3}, {isolated, 1}, {distant, 2}};
    auto run = [&](uint64_t protection)
    {
        requests.clear();
        changes.clear();
        for (uint64_t at : addresses)
        {
            uint64_t before = leaf(at);
            uint64_t keep = before & (PTE_ADDR_MASK | PTE_SHARED_FRAME | PTE_FRAME_ALLOCATED);
            changes[at] = {before, protection ? keep | protection : 0};
        }
        // No frame or table allocation is needed for protection or unmap.
        fail_after = 0;
        if (protection) assert(page_table_update_flags_range(&directory, start, end, protection));
        else unmap_page_range(&directory, start, end - start);
        fail_after = -1;
        assert(requests == expected);
        for (const auto &[at, change] : changes)
        {
            assert(change.acknowledged && change.released == !protection);
            assert(leaf(at) == change.after);
            uint64_t flags = 0;
            assert(page_table_get_flags(&directory, at, &flags) == bool(protection));
            if (protection) assert(flags == (change.after & ~PTE_ADDR_MASK));
        }
        assert(!leaf(gap));
        assert(leaf(start - PAGE_SIZE) == (left | writable | PTE_FRAME_ALLOCATED));
        assert(leaf(end) == (right | writable | PTE_FRAME_ALLOCATED));
    };
    requests.clear();
    unmap_page_range(&directory, start, 0);
    unmap_page_range(&directory, start, UINT64_MAX);
    page_table_update_flags_range(&directory, start, start, executable);
    assert(requests.empty());
    run(PTE_USER); // PROT_NONE must retain both ordinary and shared frames.
    run(executable);
    run(PTE_USER);
    // Retire a mixture of resident and PROT_NONE leaves in one batch.
    watched = nullptr;
    for (uint64_t at : {boundary, boundary + PAGE_SIZE, end - PAGE_SIZE})
        assert(page_table_update_flags(&directory, at, writable));
    watched = &directory;
    run(0);
    requests.clear();
    unmap_page_range(&directory, start, end - start);
    assert(requests.empty());
    watched = nullptr;
    changes.clear();
    for (uint64_t physical : shared) free_frames(physical, 1);

    // A borrowed resident leaf is cleared and invalidated, but never freed.
    uint64_t borrowed = map(start, 0);
    unmap_page_range(&directory, start, PAGE_SIZE);
    assert((requests == Requests{{start, 1}}) && frames.count(borrowed));
    free_frames(borrowed, 1);
    requests.clear();
    unmap_page(&directory, end);
    assert((requests == Requests{{end, 1}}) && !frames.count(right));
    release(table, 4);
    assert(frames.empty());
}

static void check_private_image()
{
    static_assert(PTE_PRIVATE_IMAGE == (1ULL << 10));
    constexpr uint64_t second = 2ULL << 20, first = second - PAGE_SIZE, plain = first - PAGE_SIZE;
    constexpr uint64_t end = second + PAGE_SIZE;
    constexpr uint64_t rx = PTE_USER | PTE_PRESENT, rw = rx | PTE_WRITEABLE | PTE_NO_EXECUTE;
    constexpr uint64_t sealed = PTE_SHARED_FRAME | PTE_PRIVATE_IMAGE;
    auto *root = static_cast<page_table_t *>(phys_to_virt(alloc_frames(1)));
    page_table_clear(root);
    page_directory_t directory{root};
    watched = &directory;
    watching_image = true;
    uint64_t file = alloc_frames(1), a = alloc_frames(1), b = alloc_frames(1);
    memset(phys_to_virt(a), 0x36, PAGE_SIZE);
    memset(phys_to_virt(b), 0xc7, PAGE_SIZE);
    assert(page_map_new_user_page(&directory, plain, file, rx | PTE_SHARED_FRAME));
    assert(page_map_new_user_page(&directory, first, a, rw | PTE_FRAME_ALLOCATED));
    assert(page_map_new_user_page(&directory, second, b, rx | PTE_FRAME_ALLOCATED));
    requests.clear();

    // The loader may have adopted only a prefix when the registry runs out
    // of entries. Both that prefix and the unadopted suffix have one owner.
    fail_adopt_after = 1;
    assert(!page_seal_private_image(&directory, first, end));
    assert(leaf(first) == (a | sealed | rx | PTE_NO_EXECUTE));
    assert(leaf(second) == (b | rx | PTE_FRAME_ALLOCATED));
    assert(shared_refs.size() == 1 && shared_refs.at(a) == 1);
    fail_adopt_after = -1;
    assert(page_seal_private_image(&directory, second, end));
    assert(leaf(second) == (b | sealed | rx));
    assert(!page_seal_private_image(&directory, plain, first));
    assert(!page_seal_private_image(&directory, first, second));
    assert(requests.empty());

    // Simulate a fork retaining the image and a normal MAP_SHARED backing.
    ++shared_refs.at(a);
    ++shared_refs.at(b);
    shared_refs[file] = 2;
    image_addresses = {{a, first}, {b, second}, {file, plain}};
    assert(page_table_update_flags_range(&directory, first, end, PTE_USER));
    assert(leaf(first) == (a | sealed | PTE_USER) && leaf(second) == (b | sealed | PTE_USER));
    assert(page_table_update_flags(&directory, second, rx));
    assert(!page_table_update_flags(&directory, second, rw));
    assert(leaf(second) == (b | sealed | rx));

    // Cross a page-table boundary. A failed write upgrade may leave a
    // detached prefix but cannot widen permissions anywhere in the range.
    acknowledged_leaves.clear();
    fail_after = 0;
    assert(!page_table_update_flags_range(&directory, plain, end, rw));
    assert(leaf(first) == (a | sealed | PTE_USER) && leaf(second) == (b | sealed | rx));
    assert(leaf(plain) == (file | PTE_SHARED_FRAME | rx) && acknowledged_leaves.empty());
    fail_after = 1;
    assert(!page_table_update_flags_range(&directory, plain, end, rw));
    uint64_t private_a = leaf(first) & PTE_ADDR_MASK;
    assert(private_a != a && leaf(first) == (private_a | PTE_FRAME_ALLOCATED | PTE_USER));
    assert(leaf(second) == (b | sealed | rx) && leaf(plain) == (file | PTE_SHARED_FRAME | rx));
    assert(shared_refs.at(a) == 1 && shared_refs.at(b) == 2 && shared_refs.at(file) == 2);
    fail_after = 1;
    assert(page_table_update_flags_range(&directory, plain, end, rw));
    fail_after = -1;
    uint64_t private_b = leaf(second) & PTE_ADDR_MASK;
    assert(private_b != b && leaf(second) == (private_b | PTE_FRAME_ALLOCATED | rw));
    assert(leaf(first) == (private_a | PTE_FRAME_ALLOCATED | rw));
    assert(leaf(plain) == (file | PTE_SHARED_FRAME | rw));
    assert(shared_refs.at(a) == 1 && shared_refs.at(b) == 1 && shared_refs.at(file) == 2);
    memset(phys_to_virt(private_a), 0, PAGE_SIZE);
    memset(phys_to_virt(private_b), 0, PAGE_SIZE);
    assert(*static_cast<uint8_t *>(phys_to_virt(a)) == 0x36 && *static_cast<uint8_t *>(phys_to_virt(b)) == 0xc7);

    unmap_page_range(&directory, plain, end - plain);
    assert(!frames.count(private_a) && !frames.count(private_b));
    assert(image_addresses.empty() && shared_refs.at(file) == 1);
    watching_image = false;
    watched = nullptr;
    for (uint64_t frame : {a, b, file}) shared_frame_release(frame);
    release(root, 4);
    assert(shared_refs.empty() && frames.empty());
}

static void check_local_and_huge_fallbacks()
{
    constexpr uint64_t address = 0x401000, flags = PTE_USER | PTE_PRESENT | PTE_FRAME_ALLOCATED;
    auto *root = static_cast<page_table_t *>(phys_to_virt(alloc_frames(1)));
    page_table_clear(root);
    page_directory_t directory{root};
    uint64_t physical = alloc_frames(1);
    assert(page_map_new_user_page(&directory, address, physical, flags));
    auto *l3 = static_cast<page_table_t *>(phys_to_virt(root->entries[0].value & PTE_ADDR_MASK));
    auto *l2 = static_cast<page_table_t *>(phys_to_virt(l3->entries[0].value & PTE_ADDR_MASK));
    auto &parent = l2->entries[address >> 21].value;
    const uint64_t saved = parent;
    parent |= PTE_HUGE;
    requests.clear();
    unmap_page_range(&directory, address, PAGE_SIZE);
    assert(parent == (saved | PTE_HUGE) && requests.empty() && frames.count(physical));
    parent = saved;

    kernel_page_dir.table = root;
    unsigned local = tlb_flushes;
    page_table_update_flags_range(&kernel_page_dir, address, address + PAGE_SIZE, PTE_USER | PTE_PRESENT | PTE_WRITEABLE);
    unmap_page_range(&kernel_page_dir, address, PAGE_SIZE);
    assert(requests.empty() && tlb_flushes == local + 2 && !frames.count(physical));
    kernel_page_dir.table = nullptr;
    release(root, 4);
    assert(frames.empty());
}

int main()
{
    constexpr uint64_t address = 0x401000;
    constexpr uint64_t flags = PTE_PRESENT | PTE_USER | PTE_WRITEABLE | PTE_NO_EXECUTE | PTE_FRAME_ALLOCATED;
    // Failure at each of the three table levels must undo its partial path,
    // retaining both the original root and the caller-owned data frame.
    for (int failure = 0; failure < 3; ++failure)
    {
        auto *table = static_cast<page_table_t *>(phys_to_virt(alloc_frames(1)));
        page_table_clear(table);
        page_directory_t directory{table};
        uint64_t data = alloc_frames(1);
        auto before = frames;
        requests.clear();
        rollback_root = failure ? table : nullptr;
        rollback_frame_count = before.size() + failure;
        fail_after = failure;
        assert(!page_map_new_user_page(&directory, address, data, flags));
        fail_after = -1;
        assert(!rollback_root);
        if (failure) assert((requests == Requests{{address, 1}}));
        else assert(requests.empty());
        for (auto entry : table->entries) assert(entry.value == 0);
        assert(frames == before);
        free_frames(data, 1);
        release(table, 4);
    }

    requests.clear();
    auto *table = static_cast<page_table_t *>(phys_to_virt(alloc_frames(1)));
    page_table_clear(table);
    page_directory_t directory{table};
    uint64_t data = alloc_frames(1), observed = 0;
    assert(page_map_new_user_page(&directory, address, data, flags));
    assert(page_table_get_flags(&directory, address, &observed) && observed == flags);
    assert(page_table_update_flags(&directory, address, PTE_PRESENT | PTE_USER | PTE_NO_EXECUTE));
    assert(page_table_get_flags(&directory, address, &observed));
    assert(observed == (PTE_PRESENT | PTE_USER | PTE_NO_EXECUTE | PTE_FRAME_ALLOCATED));
    assert(page_table_update_flags(&directory, address, PTE_PRESENT | PTE_USER));
    assert(page_table_get_flags(&directory, address, &observed));
    assert(observed == (PTE_PRESENT | PTE_USER | PTE_FRAME_ALLOCATED));

    auto before = frames;
    assert(!page_map_new_user_page(&directory, address, data, flags));
    assert(frames == before);
    assert(!page_map_new_user_page(&directory, 0, data, flags));
    assert(!page_map_new_user_page(&directory, address + 1, data, flags));
    assert(!page_map_new_user_page(&directory, 1ULL << 47, data, flags));
    assert(!page_map_new_user_page(&directory, address + PAGE_SIZE, 0, flags));
    assert(!page_map_new_user_page(&directory, address + PAGE_SIZE, data + 1, flags));
    assert(!page_map_new_user_page(&directory, address + PAGE_SIZE, data, PTE_PRESENT));

    for (uint64_t forbidden : {PTE_HUGE, PTE_NO_EXECUTE})
    {
        table->entries[0].value |= forbidden;
        assert(!page_map_new_user_page(&directory, address + PAGE_SIZE, data, flags));
        table->entries[0].value &= ~forbidden;
    }
    table->entries[0].value &= ~PTE_USER;
    assert(!page_map_new_user_page(&directory, address + PAGE_SIZE, data, flags));
    table->entries[0].value |= PTE_USER;
    assert(frames == before);
    release(table, 4);
    assert(frames.empty() && tlb_flushes == 1);
    assert((requests == Requests{{address, 1}, {address, 1}}));
    check_sparse_ranges();
    check_private_image();
    check_local_and_huge_fallbacks();
    puts("EPF mapping: OOM rollback, NX, sparse range invalidation and ordered frame retirement passed");
}
