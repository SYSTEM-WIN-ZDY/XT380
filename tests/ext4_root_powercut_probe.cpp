// SPDX-License-Identifier: Apache-2.0
// Disposable kernel: cut a real system-root growth transaction after commit.
#include <fs/vfs/vfs.h>
#include <fs/ext4/ext4.h>
#include <krlibc.h>
#include <ioctl.h>
#include <power.h>
#include <proto.hpp>
#include <task/pcb.h>

extern void real_mount_root() __asm__("__real__Z10mount_rootv");
extern int real_finish_all() __asm__("__real__Z17ext4fs_finish_allv");
int observe_finish_all() __asm__("__wrap__Z17ext4fs_finish_allv");
extern size_t real_write(vfs_node_t, void *, size_t, size_t) __asm__("__real__Z9vfs_writeP8vfs_nodePvmm");
extern int real_ioctl(vfs_node_t, size_t, void *) __asm__("__real__Z9vfs_ioctlP8vfs_nodemPv");
size_t observe_root_write(vfs_node_t, void *, size_t, size_t) __asm__("__wrap__Z9vfs_writeP8vfs_nodePvmm");
int observe_root_flush(vfs_node_t, size_t, void *) __asm__("__wrap__Z9vfs_ioctlP8vfs_nodemPv");
void root_powercut_probe() __asm__("__wrap__Z10mount_rootv");
extern EFI_SYSTEM_TABLE *EFI_ST;
extern BOOT_CONFIG *EFI_BC;

static bool armed, committed;
static const char path[] = "/__ext4_root_power_created";
static char tail[] = "root-durable-growth";
static unsigned char bytes[20100];
static unsigned char original[12000];

int observe_finish_all()
{
    int result = real_finish_all();
    // The asynchronous UART can still have pending bytes when firmware cuts power.
    const char *status = result == 0 ? "EXT4_ROOT_CUT CLEAN\n" : "EXT4_ROOT_CUT ERROR\n";
    while (*status) outb(0xe9, static_cast<uint8_t>(*status++));
    return result;
}

size_t observe_root_write(vfs_node_t node, void *data, size_t offset, size_t length)
{
    size_t result = real_write(node, data, offset, length);
    const uint8_t *header = static_cast<const uint8_t *>(data);
    if (armed && node && (node->type & file_block) && result == length && length >= 12 &&
        header[0] == 0xc0 && header[1] == 0x3b && header[2] == 0x39 && header[3] == 0x98 &&
        !header[4] && !header[5] && !header[6] && header[7] == 2) committed = true;
    return result;
}

int observe_root_flush(vfs_node_t node, size_t request, void *argument)
{
    int result = real_ioctl(node, request, argument);
    if (armed && committed && node && (node->type & file_block) && request == IOBLKSYNC && !result)
    {
        write_serial_string("EXT4_ROOT_CUT COMMIT_DURABLE_BEFORE_CHECKPOINT\n");
        for (;;) __asm__ volatile("pause");
    }
    return result;
}

static void finish_root_recovery()
{
    write_serial_string("EXT4_ROOT_CUT RECOVERY_WORKER_POWER_OFF\n");
    power_shutdown(EFI_ST, EFI_BC);
}

void root_powercut_probe()
{
    real_mount_root();
    if (!ext4fs_owns_node(rootdir))
    {
        write_serial_string("EXT4_ROOT_CUT FAIL root-is-not-ext4\n");
        return;
    }
    for (size_t i = 0; i < sizeof(original); ++i) original[i] = uint8_t(i * 79 + 7);
    tcb_t task = get_current_task();
    if (task) ++task->ime_storage_depth;
    vfs_node_t file = vfs_open(path);
    if (file)
    {
        size_t expected_size = 20037 + sizeof(tail) - 1;
        bool valid = file->size == expected_size && vfs_read(file, bytes, 0, expected_size) == expected_size;
        if (valid) valid = !memcmp(bytes, original, sizeof(original));
        for (size_t i = sizeof(original); valid && i < 20037; ++i) valid = bytes[i] == 0;
        if (valid) valid = !memcmp(bytes + 20037, tail, sizeof(tail) - 1);
        valid = valid && file->owner == 123 && file->group == 456 && file->mode == 0600;
        vfs_close(file);
        if (task) --task->ime_storage_depth;
        write_serial_fmt("EXT4_ROOT_CUT %s native-recovery-data-size-owner-mode\n", valid ? "PASS" : "FAIL");
        if (valid) create_kernel_thread(reinterpret_cast<void *>(finish_root_recovery), NULL,
                                         "Ext4 root recovery shutdown", NULL);
        return;
    }
    int error = vfs_mkfile_mode(path, 0600, 123, 456);
    file = !error ? vfs_open(path) : NULL;
    if (file && vfs_write(file, original, 0, sizeof(original)) == sizeof(original) && !ext4fs_sync(file))
    {
        armed = true;
        (void)vfs_write(file, tail, 20037, sizeof(tail) - 1);
    }
    write_serial_fmt("EXT4_ROOT_CUT FAIL no-cut error=%d\n", error);
}
