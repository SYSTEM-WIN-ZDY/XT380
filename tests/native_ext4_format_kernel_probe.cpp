// SPDX-License-Identifier: Apache-2.0
// Disposable-kernel probe. Production kernels contain no formatter test hooks.
#include <errno.h>
#include <fs/ext4/ext4.h>
#include <fs/vfs/vfs.h>
#include <ioctl.h>
#include <krlibc.h>
#include <power.h>
#include <proto.hpp>
#include <syscall/syscall.h>
#include <task/pcb.h>
#include <task/scheduler.h>

#ifndef XJ380_FORMAT_PACKAGE
#define XJ380_FORMAT_PACKAGE 0
#endif
#if XJ380_FORMAT_PACKAGE
#include "native_ext4_build_payload.inc"
#endif

extern void real_mount_root() __asm__("__real__Z10mount_rootv");
void native_format_mount_probe() __asm__("__wrap__Z10mount_rootv");
extern EFI_SYSTEM_TABLE *EFI_ST;
extern BOOT_CONFIG *EFI_BC;

namespace {

unsigned checks, failures;
uint8_t data[6000], actual[20000], attribute[600], saved_attribute[600];
constexpr char payload[] = "native-format-persist";

#if XJ380_FORMAT_NVME
constexpr const char *disk_family = "nvme";
constexpr const char *bus = "nvme";
constexpr uint8_t uuid_prefix = 0x4e;
#else
constexpr const char *disk_family = "sata";
constexpr const char *bus = "ahci";
constexpr uint8_t uuid_prefix = 0x41;
#endif
char devices[2][64] = {"unselected-129MiB", "unselected-62MiB"};
char whole_device[64] = "unselected-data-disk";
constexpr const char *bases[] = {"/__native_ext4_format_a", "/__native_ext4_format_b"};

bool check(const char *device, const char *operation, bool result, int error = 0)
{
    ++checks;
    if (!result)
    {
        ++failures;
        if (!error) error = vfs_last_error();
    }
    write_serial_fmt("NATIVE_EXT4_FORMAT %s bus=%s device=%s op=%s error=%d\n",
                     result ? "PASS" : "FAIL", bus, device, operation, result ? 0 : error);
    return result;
}

bool numeric_suffix(const char *name, const char *prefix)
{
    size_t length = strlen(prefix);
    if (strncmp(name, prefix, length) || !name[length]) return false;
    for (const char *p = name + length; *p; ++p)
        if (*p < '0' || *p > '9') return false;
    return true;
}

#if XJ380_FORMAT_PACKAGE
bool verify_proc_bootstrap()
{
    // Exercise the production proc mount/foreign-backend handoff and dynamic
    // self/FD lookup before any target format. These calls run after normal
    // kernel startup, not through a replacement proc implementation.
    vfs_node_t status = vfs_open("/proc/self/status");
    if (!check("procfs", "bootstrap-self-status", status != NULL)) return false;
    char text[512] = {};
    size_t bytes = vfs_read(status, text, 0, sizeof(text) - 1);
    check("procfs", "self-status-content", bytes > 0 && bytes < sizeof(text) &&
          strstr(text, "Name:") && strstr(text, "Pid:"));
    check("procfs", "self-status-close", !vfs_close(status));
    // Kernel workers legitimately have an empty descriptor table. Exercise the
    // actual FD-directory snapshot without assuming user-mode stdio exists.
    vfs_node_t descriptors = vfs_open_metadata("/proc/self/fd", false);
    if (!check("procfs", "bootstrap-self-fd-directory", descriptors && (descriptors->type & file_dir)))
    {
        if (descriptors) vfs_close(descriptors);
        return false;
    }
    check("procfs", "self-fd-directory-close", !vfs_close(descriptors));
    check("procfs", "readonly-namespace", vfs_mkfile("/proc/__unexpected_native_build_file") != 0 &&
          vfs_last_error() == EROFS);
    return !failures;
}
#endif

bool locate_targets(vfs_node_t *parts)
{
    // Whole-disk names and partition suffixes use global discovery indices.
    // Capture names under the child lock, then open outside it. Only the
    // uniquely sized, controlled blank data disk may reach the formatter.
    static char candidates[256][64];
    size_t count = 0, family_length = strlen(disk_family);
    bool overflow = false;
    vfs_node_t directory = vfs_open("/dev");
    if (!check(disk_family, "device-directory", directory != NULL)) return false;
    vfs_child_lock();
    for (list_t entry = directory->child; entry; entry = entry->next)
    {
        auto *node = static_cast<vfs_node_t>(entry->data);
        const char *name = node ? node->name : NULL;
        if (!name || strncmp(name, disk_family, family_length)) continue;
        size_t length = strlen(name);
        if (count == 256 || length + 6 > sizeof(candidates[0])) { overflow = true; break; }
        memcpy(candidates[count], "/dev/", 5);
        memcpy(candidates[count] + 5, name, length + 1);
        ++count;
    }
    vfs_child_unlock();
    vfs_close(directory);
    if (!check(disk_family, "device-enumeration", !overflow)) return false;
    unsigned whole_matches = 0;
    for (size_t i = 0; i < count; ++i)
    {
        if (!numeric_suffix(candidates[i] + 5, disk_family)) continue;
        vfs_node_t node = vfs_open(candidates[i]);
        if (node && (node->type & file_block) && node->size == 196ULL * 1024 * 1024)
        {
            memcpy(whole_device, candidates[i], strlen(candidates[i]) + 1);
            ++whole_matches;
        }
        if (node) vfs_close(node);
    }
    if (!check(disk_family, "unique-sized-whole-disk", whole_matches == 1)) return false;
    char partition_prefix[64];
    snprintf(partition_prefix, sizeof(partition_prefix), "%sp", whole_device + 5);
    unsigned partition_matches = 0;
    bool unique = true;
    for (size_t i = 0; i < count; ++i)
    {
        if (!numeric_suffix(candidates[i] + 5, partition_prefix)) continue;
        ++partition_matches;
        vfs_node_t node = vfs_open(candidates[i]);
        int index = node && (node->type & file_block) && node->size == 129ULL * 1024 * 1024 ? 0 :
                    node && (node->type & file_block) && node->size == 62ULL * 1024 * 1024 ? 1 : -1;
        if (index >= 0 && !parts[index])
        {
            parts[index] = node;
            memcpy(devices[index], candidates[i], strlen(candidates[i]) + 1);
        }
        else
        {
            unique = false;
            if (node) vfs_close(node);
        }
    }
    return check(whole_device, "unique-sized-targets", partition_matches == 2 && unique && parts[0] && parts[1]);
}

ext4_format_options options(unsigned index)
{
    ext4_format_options value = {};
    for (unsigned i = 0; i < sizeof(value.uuid); ++i) value.uuid[i] = uint8_t(0x20 + i);
    value.uuid[0] = uuid_prefix;
    value.uuid[1] = uint8_t(index + 1);
    value.time_seconds = 1730000000;
    value.journal_mib = index ? 4 : 5;
    memcpy(value.label, index ? "NATIVE-FORMAT-B" : "NATIVE-FORMAT-A", 15);
    return value;
}

bool format_device(vfs_node_t node, unsigned index)
{
    auto value = options(index);
#if XJ380_FORMAT_PACKAGE
    ext4_build_status built = {};
    int error = ext4fs_build_node(node, &value, native_build_package, sizeof(native_build_package), &built);
    if (!check(devices[index], "build-api", error == 0, error)) return false;
    if (!check(devices[index], "build-import-status", built.import_started && built.import_complete &&
               !built.quarantined && !built.import_io_failed && built.imported_objects == 6 &&
               built.written_bytes == native_build_data_bytes && built.required_blocks &&
               built.required_blocks <= built.format.free_blocks && built.required_inodes == 6)) return false;
    const ext4_format_status &status = built.format;
#else
    ext4_format_status status = {};
    int error = ext4fs_format_node(node, &value, &status);
    if (!check(devices[index], "format-api", error == 0, error)) return false;
#endif
    uint64_t bytes = uint64_t(index ? 62 : 129) * 1024 * 1024;
    bool valid = status.bytes == bytes && status.blocks == bytes / 4096 &&
                 status.groups == (index ? 1U : 2U) && status.inodes == status.groups * 8192 &&
                 status.free_blocks && status.free_blocks < status.blocks && status.metadata_durable &&
                 status.publication_started && status.primary_attempted && !status.io_failed;
    return check(devices[index], "format-status", valid);
}

bool reject_busy(vfs_node_t node, unsigned index, const char *operation)
{
    auto value = options(index);
#if XJ380_FORMAT_PACKAGE
    ext4_build_status built;
    memset(&built, 0xa5, sizeof(built));
    int error = ext4fs_build_node(node, &value, native_build_package, sizeof(native_build_package), &built);
    const ext4_format_status &status = built.format;
    bool import_inert = !built.import_started && !built.import_complete &&
                        !built.quarantined && !built.import_io_failed;
#else
    ext4_format_status status;
    memset(&status, 0xa5, sizeof(status));
    int error = ext4fs_format_node(node, &value, &status);
    bool import_inert = true;
#endif
    return check(devices[index], operation,
                 error == -EBUSY && !status.metadata_durable && !status.publication_started &&
                 !status.primary_attempted && !status.io_failed && import_inert, error);
}

#if XJ380_FORMAT_PACKAGE
bool verify_import_link(unsigned index, const char *name, const char *target)
{
    char path[128], saved[128];
    snprintf(path, sizeof(path), "%s/%s", bases[index], name);
    vfs_node_t link = vfs_open_no_follow(path);
    bool valid = link && (link->type & file_symlink);
    if (valid)
    {
        size_t length = strlen(target);
        valid = vfs_readlink(link, saved, sizeof(saved)) == length && !memcmp(saved, target, length);
    }
    check(devices[index], name, valid);
    if (link) check(devices[index], "import-link-close", !vfs_close(link));
    return valid;
}

bool verify_import(unsigned index)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/seed", bases[index]);
    vfs_node_t seed = vfs_open(path);
    if (!check(devices[index], "import-seed-lookup", seed && ext4fs_owns_node(seed))) return false;
    constexpr char expected[] = "native-package-seed";
    char saved[64];
    bool valid = vfs_read(seed, saved, 0, sizeof(saved)) == sizeof(expected) - 1 &&
                 !memcmp(saved, expected, sizeof(expected) - 1);
    check(devices[index], "import-seed-bytes", valid);
    struct stat information = {};
    int error = ext4fs_stat(seed, &information);
    check(devices[index], "import-seed-metadata", !error && information.st_uid == 123 &&
          information.st_gid == 456 && (information.st_mode & 07777) == 0640 && information.st_nlink == 2 &&
          information.st_mtim.tv_sec == 10413792000LL && information.st_mtim.tv_nsec == 123456789, error);
    size_t required = 0;
    error = vfs_getxattr(seed, "user.native-package", saved_attribute, sizeof(saved_attribute), &required);
    valid = !error && required == sizeof(saved_attribute);
    for (size_t i = 0; valid && i < sizeof(saved_attribute); ++i)
        valid = saved_attribute[i] == uint8_t(i * 97 + 23);
    check(devices[index], "import-seed-xattr", valid, error);
    snprintf(path, sizeof(path), "%s/seed-alias", bases[index]);
    vfs_node_t alias = vfs_open(path);
    struct stat alias_information = {};
    error = alias ? ext4fs_stat(alias, &alias_information) : -ENOENT;
    check(devices[index], "import-hardlink-identity", !error && alias_information.st_ino == information.st_ino &&
          alias_information.st_nlink == 2 && alias_information.st_size == sizeof(expected) - 1, error);
    if (alias) check(devices[index], "import-alias-close", !vfs_close(alias));
    snprintf(path, sizeof(path), "%s/seed-link", bases[index]);
    vfs_node_t followed = vfs_open(path);
    struct stat followed_information = {};
    error = followed ? ext4fs_stat(followed, &followed_information) : -ENOENT;
    check(devices[index], "import-symlink-follow", !error && followed_information.st_ino == information.st_ino, error);
    if (followed) check(devices[index], "import-follow-close", !vfs_close(followed));
    check(devices[index], "import-seed-close", !vfs_close(seed));
    verify_import_link(index, "seed-link", "seed");
    verify_import_link(index, "seed-cycle", "seed-cycle");
    verify_import_link(index, "dangling-import", "../unresolved");
    snprintf(path, sizeof(path), "%s/seed-directory/item", bases[index]);
    vfs_node_t item = vfs_open(path);
    constexpr char item_expected[] = "native-package-item";
    check(devices[index], "import-directory-item", item &&
          vfs_read(item, saved, 0, sizeof(saved)) == sizeof(item_expected) - 1 &&
          !memcmp(saved, item_expected, sizeof(item_expected) - 1));
    if (item) check(devices[index], "import-item-close", !vfs_close(item));
    return !failures;
}
#endif

bool mount_device(unsigned index, bool readonly)
{
    char source[96];
    snprintf(source, sizeof(source), readonly ? "ext4ro:%s" : "%s", devices[index]);
    vfs_node_t point = vfs_open(bases[index]);
    int error = -ENOENT, saved_error = ENOENT;
    if (point)
    {
        vfs_child_lock();
        void *original_handle = point->handle;
        list_t original_children = point->child;
        vfs_node_t original_root = point->root;
        uint16_t original_fsid = point->fsid;
        vfs_child_unlock();
        for (unsigned attempt = 0; attempt < 128; ++attempt)
        {
            error = vfs_mount(source, point);
            saved_error = vfs_last_error();
            // GUI startup may own a path traversal. Retry only a real EBUSY
            // with the target still unpublished. Every other errno or partial
            // publication fails immediately; production gates are unchanged.
            vfs_child_lock();
            bool unpublished = !point->is_mount && point->handle == original_handle &&
                               point->child == original_children && point->root == original_root &&
                               point->fsid == original_fsid;
            vfs_child_unlock();
            if (!error || saved_error != EBUSY || !unpublished) break;
            write_serial_fmt("NATIVE_EXT4_FORMAT RETRY bus=%s device=%s errno=%d attempt=%u\n",
                             bus, devices[index], saved_error, attempt + 1);
            scheduler_sleep_ns(10000000);
        }
    }
    if (point) vfs_close(point);
    return check(devices[index], readonly ? "mount-ro" : "mount-rw", !error, saved_error);
}

bool verify_file(unsigned index, bool readonly)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/format-result", bases[index]);
    vfs_node_t file = vfs_open(path);
    if (!check(devices[index], "lookup-result", file && ext4fs_owns_node(file))) return false;
    memset(actual, 0xff, sizeof(actual));
    bool valid = vfs_read(file, actual, 0, sizeof(actual)) == sizeof(actual);
    for (size_t i = 0; i < sizeof(actual); ++i)
        valid &= actual[i] == (i >= 37 && i < 37 + sizeof(payload) - 1 ? uint8_t(payload[i - 37]) : 0);
    check(devices[index], "remount-exact-data", valid);
    size_t required = 0;
    int error = vfs_getxattr(file, "user.native-format", saved_attribute, sizeof(saved_attribute), &required);
    check(devices[index], "remount-binary-xattr",
          !error && required == sizeof(attribute) && !memcmp(saved_attribute, attribute, sizeof(attribute)), error);
    struct stat metadata = {};
    error = ext4fs_stat(file, &metadata);
    check(devices[index], "remount-metadata", !error && metadata.st_size == sizeof(actual) &&
          (metadata.st_mode & 07777) == 0600 && metadata.st_uid == 123 && metadata.st_gid == 456, error);
    if (readonly)
    {
        check(devices[index], "readonly-write-refused", vfs_is_readonly(file) &&
              vfs_write(file, data, 0, 1) == size_t(-1) && vfs_last_error() == EROFS);
        check(devices[index], "readonly-xattr-refused",
              vfs_setxattr(file, "user.native-format", data, 1, 0) == -EROFS);
    }
    check(devices[index], "close-result", vfs_close(file) == 0);
#if XJ380_FORMAT_PACKAGE
    if (!failures) verify_import(index);
#endif
    return !failures;
}

bool mutate(unsigned index)
{
    char directory[128], first[128], destination[128], remove_path[128];
    snprintf(directory, sizeof(directory), "%s/dir", bases[index]);
    snprintf(first, sizeof(first), "%s/dir/new", bases[index]);
    snprintf(destination, sizeof(destination), "%s/format-result", bases[index]);
    snprintf(remove_path, sizeof(remove_path), "%s/removed", bases[index]);
    if (!check(devices[index], "mkdir", !vfs_mkdir_mode(directory, 0750, 123, 456)) ||
        !check(devices[index], "create", !vfs_mkfile_mode(first, 0600, 123, 456)))
        return false;
    vfs_node_t file = vfs_open(first);
    if (!check(devices[index], "open-created", file != NULL)) return false;
    check(devices[index], "sparse-write", vfs_write(file, data, 7000, sizeof(data)) == sizeof(data) &&
          file->size == 13000);
    memset(actual, 0xff, sizeof(actual));
    bool valid = vfs_read(file, actual, 0, 13000) == 13000;
    for (size_t i = 0; i < 7000; ++i) valid &= !actual[i];
    valid &= !memcmp(actual + 7000, data, sizeof(data));
    check(devices[index], "sparse-read", valid);
    check(devices[index], "shrink", !vfs_resize(file, 1027) && file->size == 1027);
    check(devices[index], "overwrite", vfs_write(file, (void *)payload, 37, sizeof(payload) - 1) ==
          sizeof(payload) - 1);
    check(devices[index], "grow", !vfs_resize(file, sizeof(actual)) && file->size == sizeof(actual));
    check(devices[index], "binary-xattr", !vfs_setxattr(file, "user.native-format", attribute,
          sizeof(attribute), 0));
    check(devices[index], "rename", !vfs_rename(file, destination));
    vfs_node_t old = vfs_open(first);
    check(devices[index], "old-name-gone", !old);
    if (old) vfs_close(old);
    check(devices[index], "sync", !ext4fs_sync(file));
    check(devices[index], "busy-unmount", vfs_unmount(bases[index]) != 0 && vfs_last_error() == EBUSY);
    check(devices[index], "close-created", !vfs_close(file));
    check(devices[index], "create-delete-target", !vfs_mkfile(remove_path));
    vfs_node_t removed = vfs_open(remove_path);
    check(devices[index], "delete-target-write", removed && vfs_write(removed, data, 0, sizeof(data)) ==
          sizeof(data));
    if (removed) check(devices[index], "delete", !vfs_delete_owned(removed));
    else check(devices[index], "delete", false);
    return !failures && verify_file(index, false);
}

void format_worker()
{
    for (size_t i = 0; i < sizeof(data); ++i) data[i] = uint8_t(i * 79 + 7);
    for (size_t i = 0; i < sizeof(attribute); ++i) attribute[i] = uint8_t(i * 73 + 11);
    vfs_node_t parts[2] = {};
    bool ready = true;
#if XJ380_FORMAT_PACKAGE
    ready = verify_proc_bootstrap();
#endif
    ready = ready && locate_targets(parts);
    for (unsigned i = 0; i < 2; ++i)
        ready &= check(devices[i], "blank-target-size", parts[i] && (parts[i]->type & file_block) &&
                       parts[i]->size == uint64_t(i ? 62 : 129) * 1024 * 1024);
    if (ready && format_device(parts[0], 0))
    {
        ready &= check(devices[0], "mountpoint", !vfs_mkdir(bases[0]));
        ready = ready && mount_device(0, false);
        if (ready) ready = reject_busy(parts[0], 0, "rw-mounted-format-refused");
        vfs_node_t whole = ready ? vfs_open(whole_device) : NULL;
        if (ready) ready = check(devices[0], "whole-disk-lookup", whole != NULL) &&
                           reject_busy(whole, 0, "whole-disk-overlap-refused");
        if (whole) vfs_close(whole);
        if (ready) ready = format_device(parts[1], 1); // Offline sibling must remain usable.
        if (ready) ready &= check(devices[1], "mountpoint", !vfs_mkdir(bases[1]));
        if (ready) ready = mount_device(1, false);
        for (unsigned i = 0; ready && i < 2; ++i) ready = mutate(i);
        for (unsigned i = 0; ready && i < 2; ++i)
            ready = check(devices[i], "clean-unmount", !vfs_unmount(bases[i]));
        for (unsigned i = 0; ready && i < 2; ++i)
        {
            ready = mount_device(i, true) && reject_busy(parts[i], i, "ro-mounted-format-refused") &&
                    verify_file(i, true);
            if (ready) ready = check(devices[i], "ro-unmount", !vfs_unmount(bases[i]));
            if (ready) ready = mount_device(i, false) && verify_file(i, false);
            if (ready) ready = check(devices[i], "final-unmount", !vfs_unmount(bases[i]));
        }
    }
    if (!ready && !failures) check("worker", "stage-completion", false);
    for (vfs_node_t part : parts) if (part) vfs_close(part);
    write_serial_fmt("NATIVE_EXT4_FORMAT DONE %s bus=%s checks=%u failures=%u\n",
                     failures ? "FAIL" : "PASS", bus, checks, failures);
    power_shutdown(EFI_ST, EFI_BC);
}

} // namespace

void native_format_mount_probe()
{
    real_mount_root();
    size_t task = create_kernel_thread(reinterpret_cast<void *>(format_worker), NULL,
                                      (char *)"native-ext4-format", NULL);
    if (int64_t(task) < 0) write_serial_string("NATIVE_EXT4_FORMAT FAIL kernel-worker-create\n");
}
