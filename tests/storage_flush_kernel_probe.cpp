// SPDX-License-Identifier: Apache-2.0
// Disposable-kernel probe: exercise actual AHCI/NVMe block I/O and JBD2 writes.
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <fs/vfs/vfs.h>
#include <fs/ext4/ext4.h>
#include <errno.h>
#include <ioctl.h>
#include <krlibc.h>
#include <task/pcb.h>
#include <syscall/syscall.h>

extern void real_mount_root() __asm__("__real__Z10mount_rootv");
void storage_flush_probe() __asm__("__wrap__Z10mount_rootv");

static bool read_device(void *context, uint64_t offset, void *output, xjext4::Size bytes)
{
    return vfs_read((vfs_node_t)context, output, offset, bytes) == bytes;
}

static bool write_device(void *context, uint64_t offset, const void *input, xjext4::Size bytes)
{
    return vfs_write((vfs_node_t)context, (void *)input, offset, bytes) == bytes;
}

static bool flush_device(void *context)
{
    return vfs_ioctl((vfs_node_t)context, IOBLKSYNC, NULL) == 0;
}

static bool exercise(const char *path)
{
    vfs_node_t device = vfs_open(path);
    if (!device) { write_serial_fmt("STORAGE_WRITE FAIL open %s\n", path); return false; }
    uint8_t magic[2] = {};
    size_t magic_bytes = vfs_read(device, magic, 1024 + 0x38, sizeof(magic));
    write_serial_fmt("STORAGE_WRITE TRACE %s size=%llu magic=%x/%x read=%llu\n", path,
                     (uint64_t)device->size, magic[0], magic[1], (uint64_t)magic_bytes);
    auto *workspace = (xjext4::WriteWorkspace *)calloc(1, sizeof(xjext4::WriteWorkspace));
    auto *session = (xjext4::WriteSession *)calloc(1, sizeof(xjext4::WriteSession));
    bool ok = workspace && session && flush_device(device);
    xjext4::WriteDevice io = {read_device, write_device, flush_device, device, device->size, nullptr};
    int error = ok ? session->open(io, *workspace) : -1;
    write_serial_fmt("STORAGE_WRITE TRACE %s session-open=%d\n", path, error);
    xjext4::Inode root, file;
    if (!error) error = session->view().read_inode(2, root);
    if (!error) error = session->view().lookup(root, "target", file);
    const char replacement[] = "native-journal-write";
    xjext4::Size completed = 0;
    if (!error) error = session->pwrite(file.number, 17, replacement, sizeof(replacement) - 1,
                                       1730000000, completed);
    write_serial_fmt("STORAGE_WRITE TRACE %s overwrite=%d\n", path, error);
    char actual[sizeof(replacement)] = {};
    xjext4::Size read = 0;
    if (!error) error = session->view().read(file, 17, actual, sizeof(replacement) - 1, read);
    if (!error && (read != sizeof(replacement) - 1 || completed != read ||
                   memcmp(actual, replacement, read))) error = -1;
    if (!error) error = session->sync();
    if (!error) error = session->close();
    if (!error && !flush_device(device)) error = -1;
    write_serial_fmt("STORAGE_WRITE TRACE %s close=%d\n", path, error);
    // Exercise the explicit kernel API through the ordinary RO mount/cache.
    const char *mount_path = "/__storage_write";
    if (!error) error = vfs_mkdir(mount_path);
    vfs_node_t point = !error ? vfs_open(mount_path) : NULL;
    char readonly_source[80];
    snprintf(readonly_source, sizeof(readonly_source), "ext4ro:%s", path);
    if (!error) error = point ? vfs_mount(readonly_source, point) : -1;
    write_serial_fmt("STORAGE_WRITE TRACE %s vfs-mount=%d\n", path, error);
    if (point) vfs_close(point);
    vfs_node_t node = !error ? vfs_open("/__storage_write/target") : NULL;
    vfs_node_t alias = !error ? vfs_open("/__storage_write/alias") : NULL;
    if (!error && (!node || !alias)) error = -1;
    const char second[] = "kernel-cache-write";
    size_t done = 0;
    if (!error) error = ext4fs_pwrite_existing(node, 37, second, sizeof(second) - 1, 1730000042, &done);
    write_serial_fmt("STORAGE_WRITE TRACE %s kernel-overwrite=%d\n", path, error);
    char verify[sizeof(second)] = {};
    if (!error && (done != sizeof(second) - 1 ||
                   vfs_read(alias, verify, 37, done) != done || memcmp(verify, second, done))) error = -1;
    struct stat information;
    if (!error) error = ext4fs_stat(alias, &information);
    if (!error && information.st_mtim.tv_sec != 1730000042) error = -1;
    if (!error && (vfs_write(alias, (void *)second, 37, done) != (size_t)-1 || vfs_last_error() != EROFS)) error = -1;
    if (alias) vfs_close(alias);
    if (node) vfs_close(node);
    if (!error) error = vfs_unmount(mount_path);
    write_serial_fmt("STORAGE_WRITE %s %s error=%d\n", !error ? "PASS" : "FAIL", path, error);
    free(session);
    free(workspace);
    vfs_close(device);
    return error == 0;
}

void storage_flush_probe()
{
    real_mount_root();
    tcb_t task = get_current_task();
    if (task) ++task->ime_storage_depth;
    bool ahci = exercise("/dev/sata1p1");
    bool nvme = exercise("/dev/nvme1p2");
    if (task) --task->ime_storage_depth;
    write_serial_fmt("STORAGE_WRITE DONE %s\n", ahci && nvme ? "PASS" : "FAIL");
}
