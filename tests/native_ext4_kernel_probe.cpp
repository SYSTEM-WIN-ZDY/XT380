// SPDX-License-Identifier: Apache-2.0
// Linked into a disposable test kernel only; the normal kernel has no hooks.
#include <errno.h>
#include <fs/ext4/ext4.h>
#include <fs/vfs/vfs.h>
#include <krlibc.h>

extern void real_mount_root() __asm__("__real__Z10mount_rootv");
void native_ext4_probe() __asm__("__wrap__Z10mount_rootv");

static unsigned failures;

static void check(const char *name, bool result)
{
    write_serial_fmt("NATIVE_EXT4 %s %s\n", result ? "PASS" : "FAIL", name);
    if (!result) ++failures;
}

void native_ext4_probe()
{
    real_mount_root();
    check("mountpoint", vfs_mkdir("/__native_ext4") == 0);
    vfs_node_t point = vfs_open("/__native_ext4");
    int mounted = point ? vfs_mount("ext4ro:/dev/sata1p1", point) : -1;
    check("mount-readonly", mounted == 0);
    if (point) vfs_close(point);
    if (mounted != 0)
    {
        write_serial_string("NATIVE_EXT4 DONE FAIL\n");
        return;
    }
    vfs_node_t file = vfs_open("/__native_ext4/nested/readme");
    check("lookup", file && ext4fs_owns_node(file));
    char data[64] = {};
    check("read", file && vfs_read(file, data, 0, 20) == 20 && !memcmp(data, "native ext4 fixture\n", 20));
    check("readonly-flag", file && vfs_is_readonly(file));
    char byte = 'x';
    check("write-erofs", file && vfs_write(file, &byte, 0, 1) == (size_t)-1 && vfs_last_error() == EROFS);
    check("resize-erofs", file && vfs_resize(file, 0) != 0 && vfs_last_error() == EROFS);
    check("delete-erofs", file && vfs_delete(file) != 0 && vfs_last_error() == EROFS);
    check("rename-erofs", file && vfs_rename(file, "/__native_ext4/new-name") != 0 &&
                          vfs_last_error() == EROFS);
    check("mkdir-erofs", vfs_mkdir("/__native_ext4/new-directory") != 0 && vfs_last_error() == EROFS);
    vfs_node_t missing = vfs_open("/__native_ext4/new-directory");
    check("no-phantom-directory", !missing);
    if (missing) vfs_close(missing);
    check("create-erofs", vfs_mkfile("/__native_ext4/new-file") != 0 && vfs_last_error() == EROFS);
    missing = vfs_open("/__native_ext4/new-file");
    check("no-phantom-file", !missing);
    if (missing) vfs_close(missing);
    vfs_node_t link = vfs_open("/__native_ext4/link");
    check("symlink", link && file && link->inode == file->inode);
    if (link) vfs_close(link);
    check("busy-unmount", vfs_unmount("/__native_ext4") != 0);
    if (file) vfs_close(file);
    check("unmount", vfs_unmount("/__native_ext4") == 0);
    point = vfs_open("/__native_ext4");
    check("remount", point && vfs_mount("ext4ro:/dev/sata1p1", point) == 0);
    if (point) vfs_close(point);
    check("unmount-again", vfs_unmount("/__native_ext4") == 0);
    vfs_mkdir("/__native_ext4_b");
    point = vfs_open("/__native_ext4");
    check("mount-a", point && vfs_mount("ext4ro:/dev/sata1p1", point) == 0);
    if (point) vfs_close(point);
    point = vfs_open("/__native_ext4_b");
    check("mount-b", point && vfs_mount("ext4ro:/dev/sata1p2", point) == 0);
    if (point) vfs_close(point);
    check("unmount-a", vfs_unmount("/__native_ext4") == 0);
    point = vfs_open("/__native_ext4");
    check("reject-duplicate-with-free-slot", point && vfs_mount("ext4ro:/dev/sata1p2", point) != 0);
    if (point) vfs_close(point);
    check("unmount-b", vfs_unmount("/__native_ext4_b") == 0);
    vfs_mkdir("/__native_ext4_bad");
    point = vfs_open("/__native_ext4_bad");
    void *old_handle = point ? point->handle : NULL;
    unsigned old_id = point ? point->fsid : 0;
    for (unsigned attempt = 0; attempt < 2; ++attempt)
    {
        check("reject-bad-symlink-mount", point && vfs_mount("ext4ro:/dev/sata1p3", point) != 0);
        check("failed-mount-keeps-original", point && point->handle == old_handle && point->fsid == old_id &&
                                              !point->child && !point->is_mount);
    }
    if (point) vfs_close(point);
    write_serial_fmt("NATIVE_EXT4 DONE %s failures=%u\n", failures ? "FAIL" : "PASS", failures);
}
