// SPDX-License-Identifier: Apache-2.0
// Linked only into a disposable QEMU kernel; the shipped driver has no hooks.
#include <block_access.h>
#include <device.h>
#include <errno.h>
#include <fs/ntfs/ntfs.h>
#include <fs/vfs/vfs.h>
#include <ioctl.h>
#include <krlibc.h>
#include <user/permissions.h>

static_assert(BlockSyncRequest == IOBLKSYNC, "native block-sync request must preserve the existing ABI");

extern void   real_mount_root() __asm__("__real__Z10mount_rootv");
void          ntfs_probe() __asm__("__wrap__Z10mount_rootv");
extern size_t real_write(vfs_node_t, void *, size_t, size_t) __asm__("__real__Z9vfs_writeP8vfs_nodePvmm");
size_t        watched_write(vfs_node_t, void *, size_t, size_t) __asm__("__wrap__Z9vfs_writeP8vfs_nodePvmm");
extern int    real_ioctl(vfs_node_t, size_t, void *) __asm__("__real__Z9vfs_ioctlP8vfs_nodemPv");
int           watched_ioctl(vfs_node_t, size_t, void *) __asm__("__wrap__Z9vfs_ioctlP8vfs_nodemPv");

static unsigned failures, write_attempts, flush_attempts, unaligned_writes;
static bool     tracking, experimental_writes, fail_flush;
static uint64_t target_devices[8];
static unsigned target_count;

static bool target(vfs_node_t node)
{
    if (!tracking || !node || !(node->type & file_block)) return false;
    for (unsigned i = 0; i < target_count; ++i)
        if (node->rdev == target_devices[i]) return true;
    return false;
}

size_t watched_write(vfs_node_t node, void *data, size_t offset, size_t length)
{
    if (target(node))
    {
        ++write_attempts;
        auto *device = get_device(node->rdev);
        if (!device || !device->sector_size || (offset | length) % device->sector_size) ++unaligned_writes;
        if (!experimental_writes)
        {
            permissions_set_file_error(EROFS);
            return size_t(-1);
        }
    }
    return real_write(node, data, offset, length);
}

int watched_ioctl(vfs_node_t node, size_t request, void *argument)
{
    if (target(node) && request == IOBLKSYNC)
    {
        ++flush_attempts;
        if (experimental_writes && fail_flush)
        {
            permissions_set_file_error(EIO);
            return -EIO;
        }
        if (!experimental_writes)
        {
            permissions_set_file_error(EROFS);
            return -EROFS;
        }
    }
    return real_ioctl(node, request, argument);
}

static void check(const char *name, bool result)
{
    write_serial_fmt("%s %s %s errno=%d\n", experimental_writes ? "NTFS_P3" : "NTFS_P2", result ? "PASS" : "FAIL", name,
                     result ? 0 : vfs_last_error());
    if (!result) ++failures;
}

static void exercise(const char *device, const char *base)
{
    char path[160], source[96], automatic[96];
    snprintf(automatic, sizeof(automatic), "/mnt/%s", device + 5);
    vfs_node_t point   = vfs_open(automatic);
    bool       mounted = point && point->is_mount;
    if (point) vfs_close(point);
    if (mounted) check("release-automount", vfs_unmount(automatic) == 0);
    check("mountpoint", vfs_mkdir(base) == 0);
    point = vfs_open(base);
    snprintf(source, sizeof(source), "ntfsro:%s", device);
    int result = point ? vfs_mount(source, point) : -1;
    if (point) vfs_close(point);
    check("mount-readonly", result == 0);
    if (result) return;
    snprintf(path, sizeof(path), "%s/resident.txt", base);
    vfs_node_t file = vfs_open(path);
    check("lookup-and-metadata", file && ntfsfs_owns_node(file) && file->size == 22 && file->mode == 0444);
    char       text[64]   = {};
    const char resident[] = "NTFS resident fixture\n";
    check("resident-read", file && vfs_read(file, text, 0, sizeof(resident) - 1) == sizeof(resident) - 1 &&
                               !memcmp(text, resident, sizeof(resident) - 1));
    check("readonly-property", file && vfs_is_readonly(file));
    char byte = 'x';
    check("write-erofs", file && vfs_write(file, &byte, 0, 1) == size_t(-1) && vfs_last_error() == EROFS);
    check("resize-erofs", file && vfs_resize(file, 0) != 0 && vfs_last_error() == EROFS);
    check("delete-erofs", file && vfs_delete(file) != 0 && vfs_last_error() == EROFS);
    snprintf(path, sizeof(path), "%s/changed", base);
    check("rename-erofs", file && vfs_rename(file, path) != 0 && vfs_last_error() == EROFS);
    check("mkdir-erofs", vfs_mkdir(path) != 0 && vfs_last_error() == EROFS);
    check("create-erofs", vfs_mkfile(path) != 0 && vfs_last_error() == EROFS);
    vfs_node_t absent = vfs_open(path);
    check("failed-create-not-visible", !absent);
    if (absent) vfs_close(absent);
    check("busy-unmount", vfs_unmount(base) != 0 && vfs_last_error() == EBUSY);
    snprintf(path, sizeof(path), "%s/resident.txt", base);
    vfs_node_t cached = vfs_open(path);
    check("busy-unmount-keeps-cached-node", cached && cached == file);
    if (cached) vfs_close(cached);
    if (file) vfs_close(file);
    snprintf(path, sizeof(path), "%s/nonresident.bin", base);
    file = vfs_open(path);
    static uint8_t buffer[4096];
    bool           valid = file && vfs_read(file, buffer, 4090, sizeof(buffer)) == sizeof(buffer);
    for (unsigned i = 0; i < sizeof(buffer) && valid; ++i)
        valid = buffer[i] == uint8_t((uint64_t(i + 4090) * 79 + 17) % 256);
    check("nonresident-random-read", valid);
    check("eof", file && vfs_read(file, buffer, 12000, 10) == 0);
    if (file) vfs_close(file);
    snprintf(path, sizeof(path), "%s/中文-🌟.txt", base);
    file                 = vfs_open(path);
    const char unicode[] = "只读 NTFS\n";
    check("unicode-name-and-content", file && vfs_read(file, text, 0, sizeof(unicode) - 1) == sizeof(unicode) - 1 &&
                                          !memcmp(text, unicode, sizeof(unicode) - 1));
    if (file) vfs_close(file);
#ifndef NTFS_P3_METADATA_PROBE
    if (strstr(device, "nvme"))
    {
        snprintf(path, sizeof(path), "%s/RESIDENT.TXT", base);
        vfs_node_t folded = vfs_open(path);
        snprintf(path, sizeof(path), "%s/resident.txt", base);
        vfs_node_t original = vfs_open(path);
        check("case-fold-keeps-vnode-identity", folded && folded == original);
        snprintf(path, sizeof(path), "%s/RESIDE~1.TXT", base);
        vfs_node_t short_name = vfs_open(path);
        check("dos-alias-keeps-vnode-identity", short_name && short_name == original);
        if (short_name) vfs_close(short_name);
        if (folded) vfs_close(folded);
        if (original) vfs_close(original);
        snprintf(path, sizeof(path), "%s/äPFEL.TXT", base);
        folded = vfs_open(path);
        check("unicode-upcase-table", folded && vfs_read(folded, text, 0, sizeof(unicode) - 1) == sizeof(unicode) - 1 &&
                                          !memcmp(text, unicode, sizeof(unicode) - 1));
        if (folded) vfs_close(folded);
        snprintf(path, sizeof(path), "%s/CaseSensitive/Exact.txt", base);
        original = vfs_open(path);
        check("case-sensitive-directory-exact", original != nullptr);
        if (original) vfs_close(original);
        snprintf(path, sizeof(path), "%s/CaseSensitive/exact.txt", base);
        original = vfs_open(path);
        check("case-sensitive-directory-mismatch", !original && vfs_last_error() == ENOENT);
        if (original) vfs_close(original);
    }
#endif
    vfs_mkdir("/__ntfs_alias");
    point               = vfs_open("/__ntfs_alias");
    void    *old_handle = point ? point->handle : nullptr;
    unsigned old_fsid   = point ? point->fsid : 0;
    check("duplicate-mount-ebusy", point && vfs_mount(source, point) != 0 && vfs_last_error() == EBUSY);
    check("failed-mount-preserves-target",
          point && point->handle == old_handle && point->fsid == old_fsid && !point->is_mount && !point->child);
    if (point) vfs_close(point);
    check("unmount", vfs_unmount(base) == 0);
    point = vfs_open(base);
    check("remount", point && vfs_mount(source, point) == 0);
    if (point) vfs_close(point);
    check("second-unmount", vfs_unmount(base) == 0);
}

#ifdef NTFS_P3_WRITE_PROBE
#    ifndef NTFS_P3_METADATA_PROBE
static void exercise_writer(const char *device, const char *base)
{
    char       source[96], path[160];
    vfs_node_t point = vfs_open(base);
    snprintf(source, sizeof(source), "ntfsrw:%s", device);
    int result = point ? vfs_mount(source, point) : -1;
    if (point) vfs_close(point);
    check("explicit-experimental-mount", result == 0);
    if (result) return;
    snprintf(path, sizeof(path), "%s/nonresident.bin", base);
    vfs_node_t file = vfs_open(path);
    check("overwrite-property", file && !vfs_is_readonly(file) && file->mode == 0644);
    uint8_t payload[30], readback[30];
    memset(payload, 0xb6, sizeof(payload));
    check("durable-fragmented-overwrite", file && vfs_write(file, payload, 4090, sizeof(payload)) == sizeof(payload));
    check("overwrite-readback", file && vfs_read(file, readback, 4090, sizeof(readback)) == sizeof(readback) &&
                                    !memcmp(payload, readback, sizeof(payload)));
    unsigned before = write_attempts;
    check("eof-growth-refused", file && vfs_write(file, payload, 11999, 2) == size_t(-1) && vfs_last_error() == EFBIG);
    check("resize-unsupported", file && vfs_resize(file, 0) != 0 && vfs_last_error() == EOPNOTSUPP);
    check("busy-writer-unmount", vfs_unmount(base) != 0 && vfs_last_error() == EBUSY);
    check("explicit-flush", file && vfs_ioctl(file, IOBLKSYNC, nullptr) == 0);
    if (file) vfs_close(file);
    snprintf(path, sizeof(path), "%s/resident.txt", base);
    file = vfs_open(path);
    check("resident-metadata-write-refused",
          file && vfs_write(file, payload, 0, 1) == size_t(-1) && vfs_last_error() == EOPNOTSUPP);
    if (file) vfs_close(file);
    snprintf(path, sizeof(path), "%s/new-directory", base);
    check("directory-mutation-refused", vfs_mkdir(path) != 0 && vfs_last_error() == EOPNOTSUPP);
    check("rejections-send-no-device-writes", write_attempts == before);
    check("writer-unmount", vfs_unmount(base) == 0);
    point = vfs_open(base);
    snprintf(source, sizeof(source), "ntfsro:%s", device);
    result = point ? vfs_mount(source, point) : -1;
    if (point) vfs_close(point);
    check("readonly-remount-after-write", result == 0);
    snprintf(path, sizeof(path), "%s/nonresident.bin", base);
    file = vfs_open(path);
    check("persisted-overwrite", file && vfs_read(file, readback, 4090, sizeof(readback)) == sizeof(readback) &&
                                     !memcmp(payload, readback, sizeof(payload)));
    if (file) vfs_close(file);
    check("final-readonly-unmount", vfs_unmount(base) == 0);
}

#    else
static void exercise_writer(const char *device, const char *base)
{
    char source[96], path[192], destination[192];
    snprintf(source, sizeof(source), "ntfsrw:%s", device);
    vfs_node_t point = vfs_open(base);
    int        error = point ? vfs_mount(source, point) : -1;
    if (point) vfs_close(point);
    check("metadata-writable-mount", error == 0);
    if (error) return;
#        ifdef NTFS_P3_WINDOWS_RECOVERY_PROBE
    snprintf(path, sizeof(path), "%s/resident.txt", base);
    vfs_node_t recovered   = vfs_open(path);
    char       restored[4] = {};
    bool       restored_ok = recovered && vfs_read(recovered, restored, 0, sizeof(restored)) == sizeof(restored);
#            ifdef NTFS_P3_TERMINAL_FORGET_PROBE
    const char *expected = "NWIN";
#            else
    const char *expected = strstr(device, "nvme") ? "NTFS" : "NWIN";
#            endif
    check("windows-log-replayed-before-publication", restored_ok && !memcmp(restored, expected, 4));
    if (recovered) vfs_close(recovered);
#        elif defined(NTFS_P3_RECOVERY_PROBE)
    snprintf(path, sizeof(path), "%s/recovered.txt", base);
    vfs_node_t recovered = vfs_open(path);
    check("native-log-replayed-before-publication", recovered && recovered->size == 0);
    if (recovered) vfs_close(recovered);
#        endif
    snprintf(path, sizeof(path), "%s/new.txt", base);
    check("create-file", vfs_mkfile(path) == 0);
    vfs_node_t temporary = vfs_open(path);
    check("unlink-file", temporary && vfs_delete_owned(temporary) == 0);
    snprintf(path, sizeof(path), "%s/newdir", base);
    check("mkdir", vfs_mkdir(path) == 0);
    snprintf(path, sizeof(path), "%s/resident.txt", base);
    vfs_node_t file = vfs_open(path);
    uint8_t    data[6000], buffer[128];
    memset(data, 0xb6, sizeof(data));
    check("resident-write-and-grow", file && vfs_write(file, data, 0, 30) == 30 && file->size == 30);
    if (file) vfs_close(file);
    snprintf(path, sizeof(path), "%s/nonresident.bin", base);
    file = vfs_open(path);
    check("allocate-and-extend",
          file && vfs_write(file, data, 14000, sizeof(data)) == sizeof(data) && file->size == 20000);
    memset(buffer, 0xff, sizeof(buffer));
    bool zero = file && vfs_read(file, buffer, 12000, sizeof(buffer)) == sizeof(buffer);
    for (unsigned i = 0; i < sizeof(buffer); ++i)
        zero = zero && !buffer[i];
    check("extension-gap-zeroed", zero);
    check("shrink-to-resident", file && vfs_resize(file, 17) == 0 && file->size == 17);
    check("grow-resident-to-nonresident", file && vfs_resize(file, 9000) == 0 && file->size == 9000);
    snprintf(destination, sizeof(destination), "%s/Renamed-中文.bin", base);
    check("unicode-rename", file && vfs_rename(file, destination) == 0);
    snprintf(path, sizeof(path), "%s/RENAMED-中文.BIN", base);
    vfs_node_t folded = vfs_open(path);
    check("renamed-case-fold-keeps-vnode", folded && folded == file);
    if (folded) vfs_close(folded);
    snprintf(path, sizeof(path), "%s/newdir/moved.bin", base);
    check("cross-directory-move", file && vfs_rename(file, path) == 0);
    check("nonempty-rmdir-refused",
          vfs_delete_owned(vfs_open((snprintf(path, sizeof(path), "%s/newdir", base), path))) != 0);
    check("move-back", file && vfs_rename(file, destination) == 0);
    if (file) vfs_close(file);
    snprintf(path, sizeof(path), "%s/newdir", base);
    check("rmdir", vfs_delete_owned(vfs_open(path)) == 0);
#        ifdef NTFS_P3_MFT_GROWTH_PROBE
#            ifndef NTFS_P3_GROWTH_FILES
#                define NTFS_P3_GROWTH_FILES 80
#            endif
    bool grew = true;
    for (unsigned i = 0; i < NTFS_P3_GROWTH_FILES && grew; ++i)
    {
        if (!(i % 40))
        {
            snprintf(path, sizeof(path), "%s/growth-%u", base, i / 40);
            grew = vfs_mkdir(path) == 0;
        }
        snprintf(path, sizeof(path), "%s/growth-%u/entry-%03u", base, i / 40, i);
        grew = grew && vfs_mkfile(path) == 0;
    }
    check("mft-growth-and-bitmap-extension", grew);
#        endif
    check("metadata-unmount", vfs_unmount(base) == 0);
    point = vfs_open(base);
    snprintf(source, sizeof(source), "ntfsro:%s", device);
    error = point ? vfs_mount(source, point) : -1;
    if (point) vfs_close(point);
    check("clean-readonly-remount", error == 0);
    file         = vfs_open(destination);
    bool content = file && file->size == 9000 && vfs_read(file, buffer, 0, sizeof(buffer)) == sizeof(buffer);
    for (unsigned i = 0; i < sizeof(buffer); ++i)
        content = content && buffer[i] == (i < 17 ? uint8_t((i * 79 + 17) % 256) : 0);
    check("metadata-persisted-content", content);
    if (file) vfs_close(file);
#        ifdef NTFS_P3_MFT_GROWTH_PROBE
    snprintf(path, sizeof(path), "%s/growth-%u/entry-%03u", base, (NTFS_P3_GROWTH_FILES - 1) / 40,
             NTFS_P3_GROWTH_FILES - 1);
    file = vfs_open(path);
    check("expanded-mft-readable-after-remount", file && file->size == 0);
    if (file) vfs_close(file);
#        endif
    check("metadata-readonly-unmount", vfs_unmount(base) == 0);
}
#    endif

static void exercise_failed_flush(const char *device, const char *base)
{
    char       source[96], path[160];
    vfs_node_t point = vfs_open(base);
    snprintf(source, sizeof(source), "ntfsrw:%s", device);
    int result = point ? vfs_mount(source, point) : -1;
    if (point) vfs_close(point);
    check("fault-test-mount", result == 0);
    if (result) return;
#    ifdef NTFS_P3_METADATA_PROBE
    snprintf(path, sizeof(path), "%s/Renamed-中文.bin", base);
#    else
    snprintf(path, sizeof(path), "%s/nonresident.bin", base);
#    endif
    vfs_node_t file = vfs_open(path);
    uint8_t    payload[30];
    memset(payload, 0xb6, sizeof(payload));
    fail_flush = true;
    check("failed-flush-reaches-vfs",
          file && vfs_write(file, payload, 4090, sizeof(payload)) == size_t(-1) && vfs_last_error() == EIO);
    fail_flush      = false;
    unsigned writes = write_attempts, flushes = flush_attempts;
    check("failed-session-write-refused",
          file && vfs_write(file, payload, 4090, sizeof(payload)) == size_t(-1) && vfs_last_error() == EIO);
    check("failed-session-read-refused",
          file && vfs_read(file, payload, 0, 1) == size_t(-1) && vfs_last_error() == EIO);
    check("failed-session-sync-refused", file && vfs_ioctl(file, IOBLKSYNC, nullptr) != 0 && vfs_last_error() == EIO);
    check("failed-session-no-more-backend-requests", writes == write_attempts && flushes == flush_attempts);
    if (file) vfs_close(file);
    check("uncertain-mount-not-released", vfs_unmount(base) != 0 && vfs_last_error() == EIO && point->is_mount);
}
#endif

void ntfs_probe()
{
    real_mount_root();
    char       partitions[2][96] = {};
    char       candidates[8][96] = {};
    unsigned   candidate_count   = 0;
    unsigned   found             = 0;
    vfs_node_t devices           = vfs_open("/dev");
    if (devices)
    {
        vfs_update(devices);
        // The probe runs during boot with no device removal. Only copy metadata
        // here; no allocation or I/O under a VFS spin lock.
        for (list_t item = devices->child; item; item = item->next)
        {
            auto *node = static_cast<vfs_node_t>(item->data);
            if (!node->name || !(node->type & file_block)) continue;
            bool sata = !strncmp(node->name, "sata1", 5), nvme = !strncmp(node->name, "nvme", 4);
            if (!sata && !nvme) continue;
#ifdef NTFS_P3_4KN_PROBE
            auto *physical = get_device(node->rdev);
            check(nvme ? "nvme-4096-logical-sector" : "ahci-512-logical-sector",
                  physical && physical->sector_size == (nvme ? 4096u : 512u));
#endif
            if (target_count < 8) target_devices[target_count++] = node->rdev;
            if (strchr(node->name, 'p') && candidate_count < 8)
                snprintf(candidates[candidate_count++], sizeof(candidates[0]), "/dev/%s", node->name);
        }
        vfs_close(devices);
    }
    // A Windows GPT disk also has an MSR partition. Probe candidates after
    // enumeration; only the NTFS partition belongs in this filesystem test.
    for (unsigned i = 0; i < candidate_count && found < 2; ++i)
    {
        vfs_node_t node = vfs_open(candidates[i]);
        uint8_t    boot[512];
        if (node && vfs_read(node, boot, 0, sizeof(boot)) == sizeof(boot) && !memcmp(boot + 3, "NTFS    ", 8))
            snprintf(partitions[found++], sizeof(partitions[0]), "%s", candidates[i]);
        if (node) vfs_close(node);
    }
    check("ahci-and-nvme-partitions", found == 2);
    tracking = true;
    for (unsigned i = 0; i < found; ++i)
    {
        write_serial_fmt("NTFS_P2 DEVICE %s\n", partitions[i]);
#ifdef NTFS_P3_RECOVERY_PROBE
        const char *base = i ? "/__ntfs_b" : "/__ntfs_a";
        vfs_mkdir(base);
        vfs_node_t point = vfs_open(base);
        char       source[96];
        snprintf(source, sizeof(source), "ntfsro:%s", partitions[i]);
        check("pending-log-readonly-refused", point && vfs_mount(source, point) != 0);
        if (point) vfs_close(point);
#else
        exercise(partitions[i], i ? "/__ntfs_b" : "/__ntfs_a");
#endif
    }
    tracking = false;
    check("zero-device-write-requests", write_attempts == 0);
    check("zero-device-flush-requests", flush_attempts == 0);
#ifdef NTFS_P3_WRITE_PROBE
    tracking = experimental_writes = true;
    write_attempts = flush_attempts = 0;
    for (unsigned i = 0; i < found; ++i)
        exercise_writer(partitions[i], i ? "/__ntfs_b" : "/__ntfs_a");
    if (found) exercise_failed_flush(partitions[0], "/__ntfs_a");
    tracking = false;
    check("device-writes-observed", write_attempts > 0);
    check("device-writes-match-logical-sector", unaligned_writes == 0);
    check("device-flushes-observed", flush_attempts > 0);
    write_serial_fmt("NTFS_P3 DONE %s failures=%u writes=%u flushes=%u\n", failures ? "FAIL" : "PASS", failures,
                     write_attempts, flush_attempts);
#else
    write_serial_fmt("NTFS_P2 DONE %s failures=%u writes=%u flushes=%u\n", failures ? "FAIL" : "PASS", failures,
                     write_attempts, flush_attempts);
#endif
}
