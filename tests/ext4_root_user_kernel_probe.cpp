// SPDX-License-Identifier: Apache-2.0
// Mount the production bound root; observe the ordinary user ELF's completion.
#include <fs/vfs/vfs.h>
#include <krlibc.h>
#include <power.h>
#include <proto.hpp>
#include <task/pcb.h>
#include <task/scheduler.h>
#include <user/permissions.h>

extern void real_mount_root() __asm__("__real__Z10mount_rootv");
void root_user_mount_probe() __asm__("__wrap__Z10mount_rootv");
extern EFI_SYSTEM_TABLE *EFI_ST;
extern BOOT_CONFIG *EFI_BC;
extern bool real_check_access(vfs_node_t, const char *, int)
    __asm__("__real__Z16vfs_check_accessP8vfs_nodePKci");
extern bool real_check_child(vfs_node_t, const char *)
    __asm__("__real__Z24vfs_check_child_creationP8vfs_nodePKc");
extern bool real_file_move(vfs_node_t, const char *)
    __asm__("__real__Z21permissions_file_moveP8vfs_nodePKc");
bool trace_access(vfs_node_t, const char *, int) __asm__("__wrap__Z16vfs_check_accessP8vfs_nodePKci");
bool trace_child(vfs_node_t, const char *) __asm__("__wrap__Z24vfs_check_child_creationP8vfs_nodePKc");
bool trace_move(vfs_node_t, const char *) __asm__("__wrap__Z21permissions_file_moveP8vfs_nodePKc");

bool trace_access(vfs_node_t node, const char *path, int operation)
{
    bool result = real_check_access(node, path, operation);
    if (!result) write_serial_fmt("ROOT_AUTH access denied op=%d node=%s path=%s error=%d\n", operation,
                                 node && node->name ? node->name : "(none)", path ? path : "(none)",
                                 permissions_file_error());
    return result;
}

bool trace_child(vfs_node_t parent, const char *name)
{
    bool result = real_check_child(parent, name);
    if (!result) write_serial_fmt("ROOT_AUTH child denied parent=%s name=%s error=%d\n",
                                 parent && parent->name ? parent->name : "(none)", name ? name : "(none)",
                                 permissions_file_error());
    return result;
}

bool trace_move(vfs_node_t node, const char *path)
{
    bool result = real_file_move(node, path);
    if (!result) write_serial_fmt("ROOT_AUTH move denied source=%s path=%s error=%d\n",
                                 node && node->name ? node->name : "(none)", path ? path : "(none)",
                                 permissions_file_error());
    return result;
}

static void observe_user_completion()
{
    for (unsigned attempt = 0; attempt < 1200; ++attempt)
    {
        vfs_node_t marker = vfs_open("/users/rootprobe/finished.ok");
        if (marker)
        {
            char bytes[5];
            bool complete = vfs_read(marker, bytes, 0, sizeof(bytes)) == sizeof(bytes);
            bool passed = complete && !memcmp(bytes, "PASS\n", 5);
            // Cache + observer are the only references after the ordinary
            // user's fsync/close. Seeing the bytes alone races its final fsync.
            vfs_child_lock();
            bool closed = marker->refcount == 2;
            vfs_child_unlock();
            vfs_close(marker);
            if (closed && complete)
            {
                write_serial_fmt("EXT4_ROOT_USER_KERNEL %s completion\n", passed ? "PASS" : "FAIL");
                // The closed reference is the I/O barrier; this only gives
                // the user's final serial result time to reach the host log.
                scheduler_sleep_ns(100000000ULL);
                power_shutdown(EFI_ST, EFI_BC);
            }
        }
        scheduler_sleep_ns(100000000ULL);
    }
    write_serial_string("EXT4_ROOT_USER_KERNEL FAIL timeout\n");
    power_shutdown(EFI_ST, EFI_BC);
}

void root_user_mount_probe()
{
    real_mount_root();
    create_kernel_thread(reinterpret_cast<void *>(observe_user_completion), NULL, "Ext4 root user verifier", NULL);
}
