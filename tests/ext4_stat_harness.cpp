// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <sys/stat.h>
#include <sys/statfs.h>
#include "native.h"

struct Mount
{
    bool writable, io_failed;
    xjext4::Volume volume;
};

struct Node
{
    Mount *mount;
    xjext4::Inode inode;
};

struct Vnode
{
    Node *handle;
    unsigned dev, blksz;
};

using vfs_node_t = Vnode *;
struct Guard
{
    enum Intent { Normal, Read };
    explicit Guard(Intent = Normal) {}
    ~Guard() {}
};
static bool ext4fs_owns_node(vfs_node_t node) { return node != nullptr; }
static bool operation_has_failed() { return false; }
static int failure(int error) { return error; }
static const xjext4::Volume &view(Mount *mount) { return mount->volume; }

#include "stat.inc"

static struct statx convert_statx(const struct stat &simple)
{
#include "statx.inc"
    return kstatx;
}

int main()
{
    Mount mount = {};
    Node entry = {&mount, {}};
    Vnode node = {&entry, 19, 0};
    auto &inode = entry.inode;
    inode.number = 81;
    inode.uid = 501;
    inode.gid = 502;
    inode.links = 3;
    inode.size = 65539;
    inode.blocks_512 = 8; // Sparse file. Neither length nor preferred I/O size determines allocation.
    mount.volume.blocks_ = 1337;
    mount.volume.free_blocks_ = 42;
    struct stat st;
    struct statfs fs;
    for (unsigned block : {1024u, 2048u, 4096u})
    {
        node.blksz = mount.volume.block_size_ = block;
        for (bool writable : {false, true})
        {
            mount.writable = writable;
            unsigned regular = 0;
            for (int mode : {S_IFREG, S_IFREG | 0444, S_IFREG | 0755, S_IFDIR | 0755, S_IFLNK | 0777,
                             S_IFCHR, S_IFBLK, S_IFSOCK, S_IFIFO})
            {
                inode.mode = mode;
                assert(ext4fs_stat(&node, &st) == 0);
                unsigned preferred = writable && block == 4096 && S_ISREG(mode) ? 8192 : block;
                assert(st.st_blksize == preferred && st.st_blocks == 8 && st.st_size == 65539);
                assert(st.st_mode == inode.mode && st.st_ino == 81 && st.st_dev == 19);
                assert(st.st_uid == 501 && st.st_gid == 502 && st.st_nlink == 3);
                const auto sx = convert_statx(st);
                assert(sx.stx_blksize == preferred && sx.stx_blocks == 8 && sx.stx_size == 65539);
                if (S_ISREG(mode)) regular = sx.stx_blksize;
                assert(ext4fs_statfs(&node, &fs) == 0);
                assert(node.blksz == block && fs.f_bsize == block && fs.f_frsize == block);
                assert(fs.f_blocks == 1337 && fs.f_bfree == 42 && fs.f_bavail == (writable ? 42u : 0u));
                assert(fs.f_flags == (writable ? 0u : 1u));
            }
            printf("ext4 %u %s: stat/statx regular=%u other=%ld, blocks=%ld x 512 B, statfs=%ld\n",
                   block, writable ? "rw" : "ro", regular, st.st_blksize, st.st_blocks, fs.f_bsize);
        }
    }
    assert(ext4fs_stat(nullptr, &st) == -EINVAL && ext4fs_stat(&node, nullptr) == -EINVAL);
    mount.io_failed = true;
    assert(ext4fs_stat(&node, &st) == -EIO && ext4fs_statfs(&node, &fs) == -EIO);
}
