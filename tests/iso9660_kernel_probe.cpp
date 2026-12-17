// SPDX-License-Identifier: Apache-2.0
// Linked only into a disposable kernel by run_iso9660_qemu.py.
#include <device.h>
#include <errno.h>
#include <fs/iso9660/iso9660.h>
#include <fs/vfs/vfs.h>
#include <krlibc.h>
#include <syscall/syscall.h>
#include <task/pcb.h>
#include <task/scheduler.h>
#include <user/permissions.h>

extern void   real_mount_root() __asm__("__real__Z10mount_rootv");
void          iso_probe() __asm__("__wrap__Z10mount_rootv");
extern size_t real_write(vfs_node_t, void *, size_t, size_t) __asm__("__real__Z9vfs_writeP8vfs_nodePvmm");
size_t        watched_write(vfs_node_t, void *, size_t, size_t) __asm__("__wrap__Z9vfs_writeP8vfs_nodePvmm");

static unsigned failures, source_writes;
static uint64_t media[3];
static unsigned media_count;
static char     parallel_files[2][192], parallel_mounts[2][96];
static unsigned parallel_count, readers_ready, readers_done, reader_errors, readers_start;

static void check(const char *name, bool passed)
{
    write_serial_fmt("ISO9660_TEST %s %s errno=%d\n", passed ? "PASS" : "FAIL", name, passed ? 0 : vfs_last_error());
    if (!passed) ++failures;
}

size_t watched_write(vfs_node_t node, void *data, size_t offset, size_t length)
{
    if (node && (node->type & file_block))
        for (unsigned i = 0; i < media_count; ++i)
            if (node->rdev == media[i])
            {
                ++source_writes;
                permissions_set_file_error(EROFS);
                return size_t(-1);
            }
    return real_write(node, data, offset, length);
}

static void exercise(const char *device, const char *base)
{
    char path[192], source[112];
    snprintf(source, sizeof(source), "iso9660:%s", device);
    snprintf(path, sizeof(path), "%s/hello.txt", base);
    vfs_node_t file   = vfs_open(path);
    bool       joliet = !file;
    if (!file)
    {
        snprintf(path, sizeof(path), "%s/中文文件.txt", base);
        file = vfs_open(path);
    }
    check("file-metadata", file && iso9660fs_owns_node(file) && file->size == 12000 && file->mode == 0444 &&
                               file->blksz == 2048 && vfs_is_readonly(file));
    if (!file) return;
    unsigned char buffer[5000];
    bool          valid = vfs_read(file, buffer, 2039, sizeof(buffer)) == sizeof(buffer);
    for (unsigned i = 0; valid && i < sizeof(buffer); ++i)
        valid = buffer[i] == uint8_t((2039 + i) * 79 + 17);
    check("unaligned-multiblock-read", valid);
    check("eof", vfs_read(file, buffer, 12000, sizeof(buffer)) == 0);
    check("write-erofs", vfs_write(file, buffer, 0, 1) == size_t(-1) && vfs_last_error() == EROFS);
    check("resize-erofs", vfs_resize(file, 0) != 0 && vfs_last_error() == EROFS);
    check("rename-erofs", vfs_rename(file, "renamed") != 0 && vfs_last_error() == EROFS);
    check("delete-erofs", vfs_delete(file) != 0 && vfs_last_error() == EROFS);
    check("busy-unmount", vfs_unmount(base) != 0 && vfs_last_error() == EBUSY);
    check("read-after-busy-unmount", vfs_read(file, buffer, 0, 1) == 1 && buffer[0] == 17);
    vfs_node_t same = vfs_open(path);
    check("busy-unmount-keeps-vnode", same == file);
    if (same) vfs_close(same);
    vfs_close(file);
    snprintf(path, sizeof(path), "%s/nested/inside.txt", base);
    file = vfs_open(path);
    check("nested-directory", file && vfs_read(file, buffer, 0, 7) == 7 && !memcmp(buffer, "nested\n", 7));
    if (file) vfs_close(file);
    snprintf(path, sizeof(path), "%s/fragmented.bin", base);
    file  = vfs_open(path);
    valid = file && file->size == 4195 && vfs_read(file, buffer, 4090, 40) == 40;
    for (unsigned i = 0; valid && i < 40; ++i)
        valid = buffer[i] == (i < 6 ? 'A' : 'B');
    check("level3-section-boundary", valid);
    if (file) vfs_close(file);
    snprintf(path, sizeof(path), "%s/version.txt", base);
    file = vfs_open(path);
    check("highest-file-version", file && vfs_read(file, buffer, 0, 3) == 3 && !memcmp(buffer, "new", 3));
    if (file) vfs_close(file);
    snprintf(path, sizeof(path), "%s/newfile", base);
    check("create-erofs", vfs_mkfile(path) != 0 && vfs_last_error() == EROFS);
    check("mkdir-erofs", vfs_mkdir(path) != 0 && vfs_last_error() == EROFS);
    if (!joliet)
    {
        snprintf(path, sizeof(path), "%s/HELLO.TXT", base);
        file = vfs_open(path);
        check("plain-ascii-case", file != nullptr);
        if (file) vfs_close(file);
    }
    vfs_node_t    point = vfs_open(base);
    struct statfs usage = {};
    check("statfs-capacity-and-readonly", point && iso9660fs_statfs(point, &usage) == 0 && usage.f_type == 0x9660 &&
                                              usage.f_blocks == 64 && usage.f_bsize == 2048 && !usage.f_bfree &&
                                              !usage.f_bavail && (usage.f_flags & 1));
    if (point) vfs_close(point);
    vfs_mkdir("/__iso_alias");
    point     = vfs_open("/__iso_alias");
    void *old = point ? point->handle : nullptr;
    check("overlapping-alias-refused", point && vfs_mount(source, point) != 0 && vfs_last_error() == EBUSY);
    check("failed-mount-keeps-target", point && !point->is_mount && !point->child && point->handle == old);
    if (point) vfs_close(point);
    check("unmount", vfs_unmount(base) == 0);
    point = vfs_open(base);
    check("remount", point && vfs_mount(source, point) == 0);
    if (point) vfs_close(point);
    check("second-unmount", vfs_unmount(base) == 0);
}

static bool await_count(unsigned *value, unsigned expected)
{
    for (unsigned retry = 0; retry < 20000; ++retry)
    {
        if (__atomic_load_n(value, __ATOMIC_ACQUIRE) == expected) return true;
        scheduler_sleep_ns(1000000);
    }
    return false;
}

static void parallel_reader(void *argument)
{
    unsigned   index = unsigned(uintptr_t(argument));
    vfs_node_t file  = vfs_open(parallel_files[index % 2]);
    if (!file) __atomic_fetch_add(&reader_errors, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&readers_ready, 1, __ATOMIC_RELEASE);
    if (!await_count(&readers_start, 1)) __atomic_fetch_add(&reader_errors, 1, __ATOMIC_RELAXED);
    unsigned char buffer[257];
    for (unsigned round = 0; file && round < 40; ++round)
    {
        size_t offset = (round * 251 + index * 97) % (12000 - sizeof(buffer));
        bool   valid  = vfs_read(file, buffer, offset, sizeof(buffer)) == sizeof(buffer);
        for (unsigned i = 0; valid && i < sizeof(buffer); ++i)
            valid = buffer[i] == uint8_t((offset + i) * 79 + 17);
        if (!valid) __atomic_fetch_add(&reader_errors, 1, __ATOMIC_RELAXED);
        scheduler_yield();
    }
    if (file) vfs_close(file);
    __atomic_fetch_add(&readers_done, 1, __ATOMIC_RELEASE);
}

static void concurrent_probe(void *)
{
    unsigned created = 0;
    for (unsigned index = 0; index < 4; ++index)
        if (int64_t(create_kernel_thread(reinterpret_cast<void *>(parallel_reader),
                                         reinterpret_cast<void *>(uintptr_t(index)), (char *)"iso9660-reader",
                                         nullptr)) >= 0)
            ++created;
    check("four-reader-tasks-created", created == 4);
    bool ready = await_count(&readers_ready, created);
    check("parallel-readers-retain-files", ready && !__atomic_load_n(&reader_errors, __ATOMIC_ACQUIRE));
    for (unsigned index = 0; ready && index < parallel_count; ++index)
        check("concurrent-unmount-ebusy", vfs_unmount(parallel_mounts[index]) != 0 && vfs_last_error() == EBUSY);
    __atomic_store_n(&readers_start, 1, __ATOMIC_RELEASE);
    bool finished = await_count(&readers_done, created);
    check("concurrent-read-bytes", finished && !__atomic_load_n(&reader_errors, __ATOMIC_ACQUIRE));
    for (unsigned index = 0; finished && index < parallel_count; ++index)
    {
        // VFS also returns EBUSY during unrelated concurrent pathname walks.
        // Normal boot starts graphics/ACPI/log workers alongside this probe.
        bool unmounted = false;
        for (unsigned retry = 0; retry < 10000; ++retry)
        {
            if (!vfs_unmount(parallel_mounts[index]))
            {
                unmounted = true;
                break;
            }
            if (vfs_last_error() != EBUSY) break;
            scheduler_sleep_ns(1000000);
        }
        check("concurrent-readers-release-mount", unmounted);
    }
    check("no-source-write-attempts-after-concurrency", source_writes == 0);
    write_serial_fmt("ISO9660_TEST DONE %s\n", failures ? "FAIL" : "PASS");
}

void iso_probe()
{
    real_mount_root();
    for (unsigned i = 0; i < 256; ++i)
    {
        device_t *device = get_device(i);
        if (device && device->flag && device->type == DEVICE_BLOCK && device->sector_size == 2048 &&
            device->size == 64 * 2048 && media_count < 3)
            media[media_count++] = i;
    }
    check("three-atapi-media", media_count == 3);
    iso9660fs_automount();
    unsigned mounted = 0, rejected = 0;
    for (unsigned i = 0; i < media_count; ++i)
    {
        device_t *device = get_device(media[i]);
        char      source[96], base[96];
        snprintf(source, sizeof(source), "/dev/%s", device->drive_name);
        snprintf(base, sizeof(base), "/mnt/%s", device->drive_name);
        vfs_node_t point = vfs_open(base);
        bool       good  = point && point->is_mount && iso9660fs_owns_node(point);
        if (point) vfs_close(point);
        if (good)
        {
            ++mounted;
            exercise(source, base);
            point = vfs_open(base);
            char explicit_source[112];
            snprintf(explicit_source, sizeof(explicit_source), "iso9660:%s", source);
            bool remounted = point && vfs_mount(explicit_source, point) == 0;
            if (point) vfs_close(point);
            check("prepare-concurrent-read-mount", remounted && parallel_count < 2);
            if (remounted && parallel_count < 2)
            {
                strcpy(parallel_mounts[parallel_count], base);
                snprintf(parallel_files[parallel_count], sizeof(parallel_files[parallel_count]), "%s/hello.txt", base);
                vfs_node_t sample = vfs_open(parallel_files[parallel_count]);
                if (!sample)
                    snprintf(parallel_files[parallel_count], sizeof(parallel_files[parallel_count]), "%s/中文文件.txt",
                             base);
                if (sample) vfs_close(sample);
                ++parallel_count;
            }
        }
        else
        {
            ++rejected;
            vfs_mkdir("/__iso_bad");
            point = vfs_open("/__iso_bad");
            char explicit_source[112];
            snprintf(explicit_source, sizeof(explicit_source), "iso9660:%s", source);
            bool cleaned = point != nullptr;
            for (unsigned retry = 0; cleaned && retry < 20; ++retry)
                cleaned = vfs_mount(explicit_source, point) != 0 && vfs_last_error() == EIO && !point->is_mount;
            check("malformed-mount-releases-all-slots", cleaned);
            if (point) vfs_close(point);
        }
    }
    check("two-good-one-malformed-volume", mounted == 2 && rejected == 1);
    check("no-source-write-attempts", source_writes == 0);
    if (!failures && parallel_count == 2)
    {
        size_t worker = create_kernel_thread(reinterpret_cast<void *>(concurrent_probe), nullptr,
                                             (char *)"iso9660-concurrent-test", nullptr);
        if (int64_t(worker) >= 0) return;
        check("create-concurrency-coordinator", false);
    }
    write_serial_string("ISO9660_TEST DONE FAIL\n");
}
