// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>

static bool child_locked;
static int fail_after = -1;
static unsigned live_allocations, retired_nodes;
static void *allocate(size_t size)
{
    assert(!child_locked);
    if (fail_after == 0) return nullptr;
    if (fail_after > 0) --fail_after;
    void *value = std::malloc(size);
    if (value) ++live_allocations;
    return value;
}
static void release(void *value)
{
    assert(!child_locked);
    if (value) { assert(live_allocations); --live_allocations; std::free(value); }
}
static char *copy_name(const char *name)
{
    char *result = static_cast<char *>(allocate(std::strlen(name) + 1));
    if (result) std::strcpy(result, name);
    return result;
}
struct vfs_node { uint32_t refcount; };
using vfs_node_t = vfs_node *;
static void vfs_child_lock() { assert(!child_locked); child_locked = true; }
static void vfs_child_unlock() { assert(child_locked); child_locked = false; }
static void vfs_close(vfs_node_t node)
{
    assert(!child_locked && node->refcount);
    if (!--node->refcount) ++retired_nodes;
}
static void write_serial_fmt(const char *, ...) {}
#define malloc allocate
#define free release
#define strdup copy_name
#include "vma_types.inc"
#include "vma_production.inc"
#undef malloc
#undef free
#undef strdup

static vma_t *mapping(vma_manager_t &manager, vfs_node_t node, unsigned long start)
{
    vma_t *vma = vma_alloc();
    assert(vma && vma_pin_file(vma, node));
    vma->vm_start = start; vma->vm_end = start + 3 * 4096;
    vma->vm_type = VMA_TYPE_FILE; vma->vm_fd = 7;
    vma->vm_name = copy_name("library"); assert(vma->vm_name);
    assert(!vma_insert(&manager, vma));
    return vma;
}

int main()
{
    // An unlinked loaded DSO must not release its inode after closing its FD.
    vfs_node node{2}; // Directory-tree ownership and one open descriptor.
    vma_manager_t manager{};
    vma_t *vma = mapping(manager, &node, 0x10000);
    assert(node.refcount == 3);
    vfs_close(&node); vfs_close(&node); // close(fd), then unlink(name).
    assert(node.refcount == 1 && !retired_nodes);
    unsigned allocations = live_allocations;
    for (int failure = 0; failure < 2; ++failure)
    {
        fail_after = failure;
        assert(vma_split(vma, 0x11000) == -1);
        assert(vma->vm_end == 0x13000 && !vma->vm_next && node.refcount == 1);
        assert(live_allocations == allocations);
    }
    fail_after = -1;
    assert(!vma_split(vma, 0x11000) && node.refcount == 2);
    assert(vma->vm_next->vm_offset == 4096);
    assert(!vma_merge(vma, vma->vm_next) && node.refcount == 1);
    assert(!vma_unmap_range(&manager, 0x11000, 0x12000) && node.refcount == 2);
    assert(!vma_unmap_range(&manager, 0x10000, 0x11000) && node.refcount == 1);
    assert(!retired_nodes);
    vma_manager_exit_cleanup(&manager);
    assert(node.refcount == 0 && retired_nodes == 1 && !live_allocations);

    // Fork clones each mapping's own pin; every allocation failure unwinds it.
    vfs_node first{1}, second{1};
    mapping(manager, &first, 0x20000); mapping(manager, &second, 0x30000);
    allocations = live_allocations;
    for (int failure = 0; failure < 4; ++failure)
    {
        vma_manager_t child{}; fail_after = failure;
        assert(!vma_manager_clone(&manager, &child));
        assert(!child.vma_list && first.refcount == 2 && second.refcount == 2);
        assert(live_allocations == allocations);
    }
    fail_after = -1;
    vma_manager_t child{}; assert(vma_manager_clone(&manager, &child));
    assert(first.refcount == 3 && second.refcount == 3);
    vma_manager_exit_cleanup(&child);
    assert(first.refcount == 2 && second.refcount == 2);

    // Reusing an FD number for a different inode must not permit VMA merging.
    auto *left = manager.vma_list, *right = left->vm_next;
    unsigned long saved = right->vm_start; right->vm_start = left->vm_end;
    assert(vma_merge(left, right) == -1); right->vm_start = saved;
    first.refcount = UINT32_MAX;
    auto *empty = vma_alloc(); assert(empty && !vma_pin_file(empty, &first));
    assert(!empty->vm_file && first.refcount == UINT32_MAX); vma_free(empty);
    first.refcount = 2;
    vma_manager_exit_cleanup(&manager);
    assert(first.refcount == 1 && second.refcount == 1 && !live_allocations);
    puts("PASS: mapped inode lifetime, split/merge/fork ownership and failure rollback");
}
