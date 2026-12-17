// SPDX-License-Identifier: Apache-2.0
// Linked into a disposable kernel; exercises the normal mutable VFS callbacks.
#include <fs/ext4/ext4.h>
#include <fs/vfs/vfs.h>
#include <krlibc.h>
#include <ioctl.h>
#include <errno.h>
#include <task/pcb.h>
#include <task/scheduler.h>
#include <syscall/syscall.h>

extern void real_mount_root() __asm__("__real__Z10mount_rootv");
void ext4_vfs_probe() __asm__("__wrap__Z10mount_rootv");

static bool exercise(const char *device, const char *base)
{
    unsigned failures = 0;
    auto check = [&](const char *operation, bool result)
    {
        write_serial_fmt("EXT4_VFS %s %s %s errno=%d\n", result ? "PASS" : "FAIL", device, operation,
                         result ? 0 : vfs_last_error());
        if (!result) ++failures;
    };
    char directory[128], first[128], destination[128], remove_path[128], unsupported[128];
    snprintf(directory, sizeof(directory), "%s/dir", base);
    snprintf(first, sizeof(first), "%s/dir/new", base);
    snprintf(destination, sizeof(destination), "%s/replaced", base);
    snprintf(remove_path, sizeof(remove_path), "%s/remove", base);
    snprintf(unsupported, sizeof(unsupported), "%s/unsupported", base);
    check("mountpoint", vfs_mkdir(base) == 0);
    vfs_node_t point = vfs_open(base);
    int mounted = point ? vfs_mount(device, point) : -1;
    if (point) vfs_close(point);
    check("mount-rw", mounted == 0);
    if (mounted) return false;
    vfs_node_t active_mount = vfs_open(base);
    check("mount-root-rename-busy", active_mount && vfs_rename(active_mount, "/__ext4_moved_mount") != 0 &&
                                     vfs_last_error() == EBUSY);
    check("mount-root-delete-busy", active_mount && vfs_delete(active_mount) != 0 && vfs_last_error() == EBUSY);
    if (active_mount) vfs_close(active_mount);
#if defined(XJ380_EXT4_EXPECT_RECOVERY)
    if (!strcmp(device, "/dev/sata1p1"))
    {
        char recovered_path[128];
        snprintf(recovered_path, sizeof(recovered_path), "%s/power-created", base);
        vfs_node_t recovered = vfs_open(recovered_path);
        struct stat recovered_info;
        check("native-powercut-replay", recovered && ext4fs_stat(recovered, &recovered_info) == 0 &&
                                        recovered_info.st_size == 0 && (recovered_info.st_mode & 07777) == 0600 &&
                                        recovered_info.st_uid == 123 && recovered_info.st_gid == 456);
        if (recovered) vfs_close(recovered);
    }
#endif
    check("mkdir", vfs_mkdir_mode(directory, 0750, 123, 456) == 0);
    check("create", vfs_mkfile_mode(first, 0600, 123, 456) == 0);
    check("duplicate-create", vfs_mkfile(first) != 0 && vfs_last_error() == EEXIST);
    vfs_node_t file = vfs_open(first);
    if (!file) { check("open-created", false); return false; }
    check("writable-property", !vfs_is_readonly(file));
    check("shared-map-refused", vfs_map(file, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, 0) ==
                                (void *)-EOPNOTSUPP && vfs_last_error() == EOPNOTSUPP);
    static uint8_t data[6000];
    static uint8_t actual[20000];
    for (size_t i = 0; i < sizeof(data); ++i) data[i] = uint8_t(i * 79 + 7);
    check("sparse-growth", vfs_write(file, data, 7000, sizeof(data)) == sizeof(data));
    check("grown-size", file->size == 13000);
    memset(actual, 0xff, sizeof(actual));
    size_t got = vfs_read(file, actual, 0, 13000);
    bool valid = got == 13000;
    for (size_t i = 0; i < 7000; ++i) valid &= actual[i] == 0;
    valid &= !memcmp(actual + 7000, data, sizeof(data));
    check("sparse-data", valid);
    check("truncate", vfs_resize(file, 1027) == 0 && file->size == 1027);
    const char payload[] = "vfs-write-after-truncate";
    check("overwrite", vfs_write(file, (void *)payload, 37, sizeof(payload) - 1) == sizeof(payload) - 1);
    check("reexpand", vfs_resize(file, sizeof(actual)) == 0 && file->size == sizeof(actual));
    memset(actual, 0xff, sizeof(actual));
    got = vfs_read(file, actual, 0, sizeof(actual));
    valid = got == sizeof(actual);
    for (size_t i = 0; i < sizeof(actual); ++i)
        valid &= actual[i] == (i >= 37 && i < 37 + sizeof(payload) - 1 ? uint8_t(payload[i - 37]) : 0);
    check("truncate-does-not-leak", valid);
    check("fsync", ext4fs_sync(file) == 0 && vfs_ioctl(file, IOBLKSYNC, NULL) == 0);
    check("resize-error", vfs_resize(file, ~uint64_t(0)) != 0 && vfs_last_error() == EFBIG);
    check("write-error", vfs_write(file, data, ~uint64_t(0) - 1, 1) == size_t(-1) && vfs_last_error() == EFBIG);
    check("failed-size-preserved", file->size == sizeof(actual));
    check("rename-cross-device", vfs_rename(file, "/__ext4_cross_device") != 0 && vfs_last_error() == EXDEV);
    check("create-replacement", vfs_mkfile(destination) == 0);
    check("rename-replace-cross-dir", vfs_rename(file, destination) == 0);
    vfs_node_t missing = vfs_open(first);
    check("old-name-gone", !missing);
    if (missing) vfs_close(missing);
    vfs_node_t alias = vfs_open(destination);
    check("new-name-visible", alias && alias->inode == file->inode && alias->size == sizeof(actual));
    struct stat info;
    check("create-metadata", ext4fs_stat(file, &info) == 0 && (info.st_mode & 07777) == 0600 &&
                             info.st_uid == 123 && info.st_gid == 456);
    if (alias) vfs_close(alias);
    check("busy-unmount", vfs_unmount(base) != 0 && vfs_last_error() == EBUSY);
    check("create-delete-target", vfs_mkfile(remove_path) == 0);
    vfs_node_t removed = vfs_open(remove_path);
    check("delete-write", removed && vfs_write(removed, data, 0, sizeof(data)) == sizeof(data));
    vfs_node_t unlinker = vfs_open(remove_path);
    check("unlink-open-file", unlinker && vfs_delete_owned(unlinker) == 0);
    check("unlinked-stat", removed && ext4fs_stat(removed, &info) == 0 && info.st_nlink == 0);
    check("unlinked-read", removed && vfs_read(removed, actual, 0, sizeof(data)) == sizeof(data) &&
                           !memcmp(actual, data, sizeof(data)));
    check("unlinked-write", removed && vfs_write(removed, data, 12000, sizeof(data)) == sizeof(data));
    check("unlinked-truncate", removed && vfs_resize(removed, 37) == 0 && removed->size == 37);
    check("unlinked-sync", removed && ext4fs_sync(removed) == 0);
    check("unlinked-busy-unmount", vfs_unmount(base) != 0 && vfs_last_error() == EBUSY);
    missing = vfs_open(remove_path);
    check("unlink-name-gone", !missing);
    if (missing) vfs_close(missing);
    check("recreate-unlinked-name", vfs_mkfile(remove_path) == 0);
    vfs_node_t recreated = vfs_open(remove_path);
    check("recreated-inode-isolated", removed && recreated && recreated->inode != removed->inode);
    if (recreated) check("recreated-name-unlink", vfs_delete_owned(recreated) == 0);
    if (removed) check("unlinked-final-close", vfs_close(removed) == 0);
    check("open-target-create-source", vfs_mkfile(first) == 0);
    check("open-target-create-target", vfs_mkfile(remove_path) == 0);
    vfs_node_t moving = vfs_open(first), held_target = vfs_open(remove_path);
    const char replacement_bytes[] = "new-inode";
    check("open-target-seed-source", moving && vfs_write(moving, (void *)replacement_bytes, 0,
          sizeof(replacement_bytes) - 1) == sizeof(replacement_bytes) - 1);
    check("open-target-seed-target", held_target && vfs_write(held_target, data, 0, sizeof(data)) == sizeof(data));
    check("rename-over-open-target", moving && vfs_rename(moving, remove_path) == 0);
    check("replaced-target-unlinked", held_target && ext4fs_stat(held_target, &info) == 0 && !info.st_nlink);
    check("replaced-target-old-data", held_target && vfs_read(held_target, actual, 0, sizeof(data)) == sizeof(data) &&
                                      !memcmp(actual, data, sizeof(data)));
    check("replaced-target-grow", held_target && vfs_write(held_target, data, 16000, sizeof(data)) == sizeof(data));
    memset(actual, 0, sizeof(actual));
    check("replacement-new-data", moving && vfs_read(moving, actual, 0, sizeof(replacement_bytes) - 1) ==
                                  sizeof(replacement_bytes) - 1 && !memcmp(actual, replacement_bytes,
                                  sizeof(replacement_bytes) - 1));
    if (held_target) check("replaced-target-final-close", vfs_close(held_target) == 0);
    if (moving) vfs_close(moving);
    moving = vfs_open(remove_path);
    if (moving) check("replacement-name-unlink", vfs_delete_owned(moving) == 0);
    check("create-symlink", vfs_symlink(unsupported, destination) == 0);
    missing = vfs_open_no_follow(unsupported);
    check("created-symlink-nofollow", missing && (missing->type & file_symlink));
    if (missing) check("created-symlink-unlink", vfs_delete(missing) == 0);
    char symlink_path[128], renamed_symlink[128];
    snprintf(symlink_path, sizeof(symlink_path), "%s/sym", base);
    snprintf(renamed_symlink, sizeof(renamed_symlink), "%s/renamed-sym", base);
    vfs_node_t symlink = vfs_open_no_follow(symlink_path);
    check("existing-symlink-rename", symlink && vfs_rename(symlink, renamed_symlink) == 0);
    if (symlink) vfs_close(symlink);
    symlink = vfs_open_no_follow(renamed_symlink);
    check("existing-symlink-unlink", symlink && vfs_delete(symlink) == 0);
    vfs_close(file);
    check("unmount", vfs_unmount(base) == 0);
    point = vfs_open(base);
    check("remount", point && vfs_mount(device, point) == 0);
    if (point) vfs_close(point);
    file = vfs_open(destination);
    memset(actual, 0xff, sizeof(actual));
    valid = file && vfs_read(file, actual, 0, sizeof(actual)) == sizeof(actual);
    for (size_t i = 0; i < sizeof(actual); ++i)
        valid &= actual[i] == (i >= 37 && i < 37 + sizeof(payload) - 1 ? uint8_t(payload[i - 37]) : 0);
    check("remount-data", valid);
    if (file) vfs_close(file);
    check("unmount-again", vfs_unmount(base) == 0);
    char readonly_source[80];
    snprintf(readonly_source, sizeof(readonly_source), "ext4ro:%s", device);
    point = vfs_open(base);
    check("explicit-ro", point && vfs_mount(readonly_source, point) == 0);
    if (point) vfs_close(point);
    file = vfs_open(destination);
    check("readonly-guard", file && vfs_is_readonly(file) &&
                           vfs_write(file, data, 0, 1) == size_t(-1) && vfs_last_error() == EROFS);
    if (file) vfs_close(file);
    check("ro-unmount", vfs_unmount(base) == 0);
    return !failures;
}

static void finish_user_test(void *)
{
    // Mount management belongs to a trusted kernel task. The user probe must
    // keep the normal EACCES policy and signal completion through ordinary I/O.
    const uint64_t started = nanoTime();
    while (nanoTime() - started < 120000000000ULL)
    {
        vfs_node_t marker = vfs_open("/__ext4_vfs_a/user-finished");
        char bytes[5] = {};
        bool ready = marker && vfs_read(marker, bytes, 0, sizeof(bytes)) == sizeof(bytes) &&
                     !memcmp(bytes, "PASS\n", sizeof(bytes));
        if (marker) vfs_close(marker);
        if (ready)
        {
            int error = vfs_unmount("/__ext4_vfs_a");
            if (!error)
            {
                write_serial_string("EXT4_CLEAN_UNMOUNT PASS\n");
                return;
            }
            if (vfs_last_error() != EBUSY)
            {
                write_serial_fmt("EXT4_CLEAN_UNMOUNT FAIL errno=%d\n", vfs_last_error());
                return;
            }
        }
        scheduler_sleep_ns(20000000ULL);
    }
    write_serial_string("EXT4_CLEAN_UNMOUNT FAIL timeout\n");
}

void ext4_vfs_probe()
{
    real_mount_root();
    tcb_t task = get_current_task();
    if (task) ++task->ime_storage_depth;
    bool ahci = exercise("/dev/sata1p1", "/__ext4_vfs_a");
    bool nvme = exercise("/dev/nvme1p2", "/__ext4_vfs_n");
    // The application exercises cross-filesystem rename against an existing
    // FAT directory; creating a directory in the system root is fixture setup.
    bool cross_ready = vfs_mkdir("/__ext4_vfs_b") == 0;
    // The temporary login ELF continues through real user-memory/syscall
    // boundaries; the trusted worker then performs the final clean unmount.
    vfs_node_t user_mount = ahci && nvme ? vfs_open("/__ext4_vfs_a") : NULL;
    bool user_ready = user_mount && vfs_mount("/dev/sata1p1", user_mount) == 0;
    if (user_mount) vfs_close(user_mount);
    if (user_ready)
        user_ready = (int64_t)create_kernel_thread((void *)finish_user_test, NULL, (char *)"ext4-test-finish", NULL) >= 0;
    if (task) --task->ime_storage_depth;
    write_serial_fmt("EXT4_VFS DONE %s\n", ahci && nvme && cross_ready && user_ready ? "PASS" : "FAIL");
}
