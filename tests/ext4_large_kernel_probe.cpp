// SPDX-License-Identifier: Apache-2.0
// Disposable-kernel probe of the production large-volume VFS and storage paths.
#include <fs/ext4/ext4.h>
#include <fs/vfs/vfs.h>
#include <ioctl.h>
#include <krlibc.h>
#include <power.h>
#include <syscall/syscall.h>
#include <task/kernel_worker.h>
#include <task/pcb.h>

extern void real_mount_root() __asm__("__real__Z10mount_rootv");
void large_volume_mount_probe() __asm__("__wrap__Z10mount_rootv");
extern EFI_SYSTEM_TABLE *EFI_ST;
extern BOOT_CONFIG *EFI_BC;

namespace
{
unsigned failures, checks;

bool check(const char *bus, const char *operation, bool result)
{
    ++checks;
    if (!result) ++failures;
    write_serial_fmt("EXT4_LARGE %s bus=%s op=%s errno=%d\n", result ? "PASS" : "FAIL", bus, operation,
                     result ? 0 : vfs_last_error());
    return result;
}

bool exercise(const char *bus, const char *device, const char *base)
{
    char path[96], renamed[96], victim_path[96];
    snprintf(path, sizeof(path), "%s/qemu-created", base);
    snprintf(renamed, sizeof(renamed), "%s/qemu-large-proof", base);
    snprintf(victim_path, sizeof(victim_path), "%s/qemu-unlinked", base);
    vfs_node_t raw = vfs_open(device);
    uint8_t super[1024] = {};
    bool ready = check(bus, "raw-device", raw && raw->size == (32ULL << 30));
    ready = ready && check(bus, "read-super", vfs_read(raw, super, 1024, sizeof(super)) == sizeof(super));
    uint32_t inodes_per_group = uint32_t(super[40]) | uint32_t(super[41]) << 8 |
                                uint32_t(super[42]) << 16 | uint32_t(super[43]) << 24;
    if (raw) vfs_close(raw);
    if (!ready || !inodes_per_group) return false;
    ready = check(bus, "mountpoint", !vfs_mkdir(base));
    vfs_node_t point = ready ? vfs_open(base) : NULL;
    int mounted = point ? vfs_mount(device, point) : -1;
    if (point) vfs_close(point);
    if (!check(bus, "mount-256-groups", !mounted)) return false;
    ready = check(bus, "create-high-group", !vfs_mkfile_mode(path, 0640, 123, 456));
    vfs_node_t file = ready ? vfs_open(path) : NULL;
    struct stat info = {};
    ready = ready && check(bus, "high-inode", file && !ext4fs_stat(file, &info) && info.st_ino &&
                                               (uint64_t(info.st_ino) - 1) / inodes_per_group >= 128);
    auto *data = static_cast<uint8_t *>(malloc(9000));
    if (!check(bus, "task-buffer", data != NULL)) return false;
    for (size_t i = 0; i < 9000; ++i) data[i] = uint8_t((i * 31 + 9) % 251);
    if (ready) ready = check(bus, "write-high-group", vfs_write(file, data, 0, 9000) == 9000);
    if (ready)
    {
        uint8_t attribute[600];
        for (size_t i = 0; i < sizeof(attribute); ++i) attribute[i] = uint8_t(i * 37 + 7);
        ready = check(bus, "external-xattr", !vfs_setxattr(file, "user.large-volume", attribute,
                                                          sizeof(attribute), 0));
    }
    if (ready)
    {
        vfs_resize(file, 20000);
        ready = check(bus, "grow", !ext4fs_stat(file, &info) && info.st_size == 20000);
        uint8_t zeros[64];
        memset(zeros, 0x55, sizeof(zeros));
        ready = ready && check(bus, "growth-zero-fill", vfs_read(file, zeros, 15000, sizeof(zeros)) == sizeof(zeros));
        bool all_zero = true;
        for (uint8_t byte : zeros) if (byte) all_zero = false;
        ready = check(bus, "growth-zero-bytes", ready && all_zero);
        vfs_resize(file, 4097);
        ready = ready && check(bus, "truncate", !ext4fs_stat(file, &info) && info.st_size == 4097);
    }
    if (ready) ready = check(bus, "rename", !vfs_rename(file, renamed));
    if (ready)
    {
        vfs_node_t old = vfs_open(path);
        vfs_node_t current = vfs_open(renamed);
        ready = check(bus, "renamed-paths", !old && current);
        if (old) vfs_close(old);
        if (current) vfs_close(current);
    }
    if (ready) ready = check(bus, "fsync", !vfs_ioctl(file, IOBLKSYNC, NULL));
    if (file) vfs_close(file);
    free(data);
    if (ready) ready = check(bus, "create-victim", !vfs_mkfile(victim_path));
    vfs_node_t victim = ready ? vfs_open(victim_path) : NULL;
    // Delete consumes its caller's reference; retain the independent open file.
    vfs_node_t unlinker = ready ? vfs_open(victim_path) : NULL;
    if (ready) ready = check(bus, "unlink-open", victim && unlinker && !vfs_delete_owned(unlinker));
    if (ready)
    {
        vfs_node_t removed = vfs_open(victim_path);
        ready = check(bus, "unlinked-path", !removed);
        if (removed) vfs_close(removed);
    }
    const char retained[] = "retained-after-unlink";
    if (ready) ready = check(bus, "write-open-orphan", vfs_write(victim, (void *)retained, 0,
                                                               sizeof(retained)) == sizeof(retained));
    if (ready)
    {
        char readback[sizeof(retained)] = {};
        ready = check(bus, "read-open-orphan", vfs_read(victim, readback, 0, sizeof(readback)) == sizeof(readback) &&
                                                    !memcmp(readback, retained, sizeof(retained)));
    }
    if (victim) vfs_close(victim);
    if (ready) ready = check(bus, "clean-unmount", !vfs_unmount(base));
    return ready;
}

void worker(void *)
{
    tcb_t task = get_current_task();
    if (task) ++task->ime_storage_depth;
    bool ahci = exercise("ahci", "/dev/sata1", "/__large_ahci");
    bool nvme = exercise("nvme", "/dev/nvme1", "/__large_nvme");
    if (task) --task->ime_storage_depth;
    if ((!ahci || !nvme) && !failures) ++failures;
    write_serial_fmt("EXT4_LARGE DONE %s checks=%u failures=%u\n", failures ? "FAIL" : "PASS", checks, failures);
    power_shutdown(EFI_ST, EFI_BC);
}
} // namespace

void large_volume_mount_probe()
{
    real_mount_root();
    size_t tid = create_kernel_worker(reinterpret_cast<void *>(worker), NULL, "large-ext4-test");
    if (int64_t(tid) < 0) write_serial_fmt("EXT4_LARGE FAIL worker=%lld\n", int64_t(tid));
}
