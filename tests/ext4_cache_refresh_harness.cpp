// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace xjext4 { struct Inode { uint32_t number; uint64_t size; }; }
struct Vnode { uint64_t size = 0; unsigned refcount = 1; };
using vfs_node_t = Vnode *;
#include "ext4_cache_types.inc"
static bool child_locked;
static void vfs_child_lock() { assert(!child_locked); child_locked = true; }
static void vfs_child_unlock() { assert(child_locked); child_locked = false; }
struct Volume
{
    std::vector<uint32_t> reads;
    uint32_t absent = 0, corrupt = 0;
    int read_inode(uint32_t number, xjext4::Inode &out)
    {
        assert(!child_locked);
        reads.push_back(number);
        if (number == absent) return -ENOENT;
        if (number == corrupt) return -EUCLEAN;
        out.number = number;
        out.size = uint64_t(number) * 111;
        return 0;
    }
};
struct Mount { Node *handles[kHandleBuckets] = {}; bool io_failed = false; Volume volume; };
static Volume &view(Mount *mount) { return mount->volume; }
static unsigned metadata_updates;
static int metadata(Node *entry, Vnode *node)
{
    assert(!child_locked);
    ++metadata_updates;
    node->size = entry->inode.size;
    return 0;
}
static unsigned releases;
static void observe_free(Node *node)
{
    assert(!child_locked);
    ++releases;
    std::free(node);
}
#define free observe_free
#include "ext4_cache_refresh_production.inc"
#undef free

static void collision_lifetime()
{
    Mount mount, other;
    constexpr uint32_t number = 17, collision = number + kHandleBuckets;
    Vnode original, alias, unrelated, replacement;
    Node *first = attach(&mount, {number, 0});
    Node *middle = attach(&mount, {collision, 0});
    Node *last = attach(&mount, {number, 0});
    Node *foreign = attach(&other, {number, 0});
    first->node = &original;
    last->node = &alias;
    middle->node = &unrelated;
    original.refcount = unrelated.refcount = 2;
    assert(!inode_is_open(&mount, number, &original, 1));
    assert(inode_is_open(&mount, collision) && !inode_is_open(&other, number));
    last->unlinked = true;
    assert(inode_is_open(&mount, number, &original, 1) && !child_locked);
    assert(refresh(&mount, number) == 0 && original.size == alias.size && original.size == 17 * 111);
    assert(!unrelated.size && !foreign->inode.size);

    // Retire both aliases, then reuse the number while their handles still exist.
    first->unlinked = true;
    mount.volume.absent = number;
    assert(refresh(&mount, number) == 0 && first->deleted && last->deleted && !middle->deleted);
    assert(!inode_is_open(&mount, number) && inode_is_open(&mount, collision));
    mount.volume.absent = 0;
    Node *fresh = attach(&mount, {number, 0});
    fresh->node = &replacement;
    unsigned before = metadata_updates;
    assert(refresh(&mount, number) == 0 && metadata_updates == before + 1 && replacement.size == 17 * 111);
    assert(handle_bucket(&mount, number) == fresh && fresh->next == last && last->next == middle);
    release(last);
    assert(fresh->next == middle && middle->next == first);
    release(first);
    assert(!middle->next);
    release(fresh);
    assert(handle_bucket(&mount, number) == middle && refresh(&mount, collision) == 0);
    assert(unrelated.size == collision * 111 && handle_bucket(&other, number) == foreign);
    release(middle);
    release(foreign);
    assert(!handle_bucket(&mount, number) && !handle_bucket(&other, number));
}

int main()
{
    constexpr unsigned total = 10000;
    std::vector<Node *> nodes(total + 2);
    std::vector<Vnode> vnodes(nodes.size());
    Mount mount;
    for (unsigned i = 0; i < nodes.size(); ++i)
    {
        nodes[i] = attach(&mount, {i < total ? i + 1 : 17, 0});
        nodes[i]->node = &vnodes[i];
    }
    unsigned indexed = 0;
    for (unsigned bucket = 0; bucket < kHandleBuckets; ++bucket)
    {
        unsigned length = 0;
        for (Node *entry = mount.handles[bucket]; entry; entry = entry->next)
        {
            assert(entry->mount == &mount && entry->inode.number % kHandleBuckets == bucket);
            assert(++length <= total / kHandleBuckets + 3);
        }
        indexed += length;
    }
    assert(indexed == nodes.size());
    assert(refresh(&mount, 17, 18, 17, 0) == 0 && !mount.io_failed);
    assert((mount.volume.reads == std::vector<uint32_t>{17, 18}) && metadata_updates == 4);
    assert(vnodes[16].size == 17 * 111 && vnodes[17].size == 18 * 111 && vnodes[18].size == 0);
    assert(vnodes[total].size == 17 * 111 && vnodes[total + 1].size == 17 * 111);

    mount.volume.reads.clear();
    mount.volume.absent = 17;
    nodes[16]->unlinked = nodes[total]->unlinked = nodes[total + 1]->unlinked = true;
    assert(refresh(&mount, 17) == 0 && !mount.io_failed && mount.volume.reads.size() == 1);
    assert(nodes[16]->deleted && nodes[total]->deleted && nodes[total + 1]->deleted);
    assert(refresh(&mount, 17) == 0 && mount.volume.reads.size() == 1);
    assert(refresh(&mount, 10001) == 0 && mount.volume.reads.size() == 1);
    assert(refresh(&mount, 0) == -EINVAL && !mount.io_failed);
    mount.volume.corrupt = 18;
    assert(refresh(&mount, 18) == -EUCLEAN && mount.io_failed);
    for (Node *entry : nodes) release(entry);
    for (Node *head : mount.handles) assert(!head);
    assert(releases == nodes.size());
    collision_lifetime();
    assert(releases == nodes.size() + 5);
    puts("Ext4 cache: bounded buckets, aliases, collisions, inode reuse, cleanup and corruption passed");
}
