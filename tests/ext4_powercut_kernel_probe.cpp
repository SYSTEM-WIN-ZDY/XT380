// SPDX-License-Identifier: Apache-2.0
// Test-only link wrappers stop after a durable JBD commit, before checkpoint.
#include <fs/vfs/vfs.h>
#include <krlibc.h>
#include <ioctl.h>
#include <task/pcb.h>

extern void real_mount_root() __asm__("__real__Z10mount_rootv");
extern size_t real_write(vfs_node_t, void *, size_t, size_t) __asm__("__real__Z9vfs_writeP8vfs_nodePvmm");
extern int real_ioctl(vfs_node_t, size_t, void *) __asm__("__real__Z9vfs_ioctlP8vfs_nodemPv");
size_t observe_write(vfs_node_t, void *, size_t, size_t) __asm__("__wrap__Z9vfs_writeP8vfs_nodePvmm");
int observe_flush(vfs_node_t, size_t, void *) __asm__("__wrap__Z9vfs_ioctlP8vfs_nodemPv");
void powercut_probe() __asm__("__wrap__Z10mount_rootv");

static bool armed, committed;

size_t observe_write(vfs_node_t node, void *data, size_t offset, size_t length)
{
    size_t result = real_write(node, data, offset, length);
    const uint8_t *bytes = (const uint8_t *)data;
    if (armed && node && (node->type & file_block) && result == length && length >= 12 &&
        bytes[0] == 0xc0 && bytes[1] == 0x3b && bytes[2] == 0x39 && bytes[3] == 0x98 &&
        !bytes[4] && !bytes[5] && !bytes[6] && bytes[7] == 2)
        committed = true;
    return result;
}

int observe_flush(vfs_node_t node, size_t request, void *argument)
{
    int result = real_ioctl(node, request, argument);
    if (armed && committed && node && (node->type & file_block) && request == IOBLKSYNC && !result)
    {
        write_serial_string("EXT4_POWERCUT COMMIT_DURABLE_BEFORE_CHECKPOINT\n");
        // No further filesystem instruction can execute. The host sends
        // SIGKILL to QEMU; it never requests a guest shutdown or unmount.
        for (;;) __asm__ volatile("pause");
    }
    return result;
}

void powercut_probe()
{
    real_mount_root();
    tcb_t task = get_current_task();
    if (task) ++task->ime_storage_depth;
    if (vfs_mkdir("/__ext4_powercut")) return;
    vfs_node_t point = vfs_open("/__ext4_powercut");
    int error = point ? vfs_mount("/dev/sata1p1", point) : -1;
    if (point) vfs_close(point);
    if (!error)
    {
        armed = true;
        error = vfs_mkfile_mode("/__ext4_powercut/power-created", 0600, 123, 456);
    }
    write_serial_fmt("EXT4_POWERCUT FAIL error=%d\n", error);
}
