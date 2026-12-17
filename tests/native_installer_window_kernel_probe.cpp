// SPDX-License-Identifier: Apache-2.0
// Disposable-kernel entry only. The production coordinator owns every phase.
#include <block_access.h>
#include <device.h>
#include <efi/root_binding.h>
#include <errno.h>
#include <fs/vfs/vfs.h>
#include <installer/factory.h>
#include <installer/package.h>
#include <krlibc.h>
#include <power.h>
#include <proto.hpp>
#include <task/pcb.h>
#include <task/scheduler.h>
#include "native_installer_payload.inc"

extern void real_mount_root() __asm__("__real__Z10mount_rootv");
void native_installer_mount_probe() __asm__("__wrap__Z10mount_rootv");
extern EFI_SYSTEM_TABLE *EFI_ST;
extern BOOT_CONFIG *EFI_BC;

namespace {

#if XJ380_INSTALLER_NVME
constexpr const char *Bus = "nvme";
constexpr uint8_t IdentityPrefix = 0x4e;
#else
constexpr const char *Bus = "ahci";
constexpr uint8_t IdentityPrefix = 0x41;
#endif
constexpr uint64_t MiB = 1048576, TargetBytes = 768 * MiB;
unsigned checks, failures;

struct ProbeContext
{
    char candidates[256][64];
    vfs_node_t target, source;
    BlockExtent target_extent, source_extent;
    uint8_t *package;
    size_t package_bytes;
    xjinstaller::FactoryOptions options;
    xjinstaller::FactoryStatus status, refusal;
    xjpak2::HeaderInfo header;
    BlockAccessToken released_parent_test;
    uint8_t sector[512];
};

// Deliberately retained through guest shutdown, including every failure path.
// The package is caller-owned immutable storage for the production API.
ProbeContext *probe;

bool check(const char *operation, bool valid, int error = 0)
{
    ++checks;
    if (!valid) ++failures;
    write_serial_fmt("NATIVE_INSTALLER_WINDOW %s bus=%s op=%s error=%d\n",
                     valid ? "PASS" : "FAIL", Bus, operation, valid ? 0 : error);
    return valid;
}

bool numeric_disk(const char *name)
{
    const char *suffix = NULL;
    if (!strncmp(name, "sata", 4)) suffix = name + 4;
    if (!strncmp(name, "nvme", 4)) suffix = name + 4;
    if (!suffix || !*suffix) return false;
    for (; *suffix; ++suffix) if (*suffix < '0' || *suffix > '9') return false;
    return true;
}

bool same_physical(const BlockExtent &a, const BlockExtent &b)
{
    return a.physical_device == b.physical_device && a.physical_generation == b.physical_generation;
}

bool locate_disks()
{
    // Identify the actual mounted source's physical generation before choosing
    // any whole node. Names alone are never source-media authentication.
    vfs_node_t root = get_rootdir();
    uint64_t root_device = root ? root->dev : uint64_t(-1);
    BlockExtent root_extent;
    int error = root_device > uint32_t(-1) ? -ENODEV :
                block_access_resolve(uint32_t(root_device), 0, &root_extent);
    if (!check("mounted-source-identity", !error, error)) return false;
    vfs_node_t directory = vfs_open("/dev");
    if (!check("device-directory", directory != NULL)) return false;
    size_t count = 0;
    bool overflow = false;
    vfs_child_lock();
    for (list_t entry = directory->child; entry; entry = entry->next)
    {
        auto *node = static_cast<vfs_node_t>(entry->data);
        const char *name = node ? node->name : NULL;
        if (!name || !numeric_disk(name)) continue;
        size_t bytes = strlen(name);
        if (count == 256 || bytes + 6 > sizeof(probe->candidates[0])) { overflow = true; break; }
        memcpy(probe->candidates[count], "/dev/", 5);
        memcpy(probe->candidates[count++] + 5, name, bytes + 1);
    }
    vfs_child_unlock();
    vfs_close(directory);
    if (!check("bounded-device-enumeration", !overflow)) return false;
    unsigned sources = 0, targets = 0;
    for (size_t index = 0; index < count; ++index)
    {
        vfs_node_t node = vfs_open(probe->candidates[index]);
        BlockExtent extent;
        error = node && (node->type & file_block) ? block_access_resolve_node(node, &extent) : -ENODEV;
        bool whole = !error && extent.device == extent.physical_device && !extent.start &&
                     extent.generation == extent.physical_generation && extent.bytes == node->size;
        if (whole && same_physical(extent, root_extent))
        {
            ++sources;
            if (!probe->source) { probe->source = node; probe->source_extent = extent; node = NULL; }
        }
        else if (whole && extent.bytes == TargetBytes)
        {
            ++targets;
            if (!probe->target) { probe->target = node; probe->target_extent = extent; node = NULL; }
        }
        if (node) vfs_close(node);
    }
    if (!check("unique-controlled-target-and-real-source", sources == 1 && targets == 1)) return false;
    return check("source-target-distinct-physical", !same_physical(probe->source_extent, probe->target_extent)) &&
           check("controlled-source-size", probe->source->size == 512 * MiB) &&
           check("controlled-target-size", probe->target->size == TargetBytes);
}

bool load_package()
{
    vfs_node_t file = vfs_open("/__factory.payload.pak");
    if (!check("package-file", file != NULL)) return false;
    uint64_t bytes = file->size;
    bool valid = check("bounded-package-size", bytes == NativeInstallerPackageBytes && bytes >= 64 &&
                       bytes <= 256 * MiB);
    if (valid)
    {
        probe->package_bytes = size_t(bytes);
        probe->package = static_cast<uint8_t *>(malloc(probe->package_bytes));
        valid = check("heap-package", probe->package != NULL);
    }
    if (valid)
        valid = check("exact-source-package-read",
                      vfs_read(file, probe->package, 0, probe->package_bytes) == probe->package_bytes);
    valid &= check("source-package-close", !vfs_close(file));
    if (!valid) return false;
    xjpak2::Limits limits;
    limits.allow_v1 = false;
    int error = xjpak2::inspect_header(probe->package, probe->package_bytes, limits, probe->header);
    // Full body/tree validation is performed by the actual production API.
    // These constants additionally pin the transported fixture's header.
    return check("transported-pak2-header", !error &&
                 xj_root_binding_le32(probe->package + 56) == NativeInstallerBodyCrc &&
                 xj_root_binding_le32(probe->package + 60) == NativeInstallerHeaderCrc, error);
}

void worker()
{
    probe = static_cast<ProbeContext *>(calloc(1, sizeof(ProbeContext)));
    bool ready = check("heap-probe-context", probe != NULL);
    if (ready) ready = locate_disks() && load_package();
    if (ready)
    {
        for (unsigned i = 0; i < 16; ++i)
        {
            probe->options.identities.disk[i] = uint8_t(0x10 + i);
            probe->options.identities.root[i] = uint8_t(0x30 + i);
            probe->options.identities.esp[i] = uint8_t(0x50 + i);
            probe->options.filesystem_uuid[i] = uint8_t(0x70 + i);
        }
        probe->options.identities.disk[0] = IdentityPrefix;
        probe->options.identities.root[0] = uint8_t(IdentityPrefix + 1);
        probe->options.identities.esp[0] = uint8_t(IdentityPrefix + 2);
        probe->options.filesystem_uuid[0] = uint8_t(IdentityPrefix + 3);
        probe->options.time_seconds = 1730000000;
        probe->options.journal_mib = 6;
        probe->options.esp_bytes = 64 * MiB;
        int error = installer_build_ext4_disk(probe->source, probe->source, &probe->options,
                                              probe->package, probe->package_bytes, &probe->refusal);
        ready = check("source-early-refusal", error == -EBUSY && !probe->refusal.io_started &&
                      !probe->refusal.activation_attempted, error);
    }
    if (ready)
    {
        write_serial_fmt("NATIVE_INSTALLER_WINDOW BUILD bus=%s bytes=%zu\n", Bus, probe->package_bytes);
        int error = installer_build_ext4_disk(probe->target, probe->source, &probe->options,
                                              probe->package, probe->package_bytes, &probe->status);
        write_serial_fmt("NATIVE_INSTALLER_WINDOW STATUS bus=%s rc=%d phase=%u reads=%llu writes=%llu "
                         "records=%llu data=%llu activation_attempted=%u activation_durable=%u\n",
                         Bus, error, unsigned(probe->status.phase), probe->status.read_bytes,
                         probe->status.written_bytes, probe->status.package_records, probe->status.package_data_bytes,
                         unsigned(probe->status.activation_attempted), unsigned(probe->status.activation_durable));
        ready = check("production-factory-complete", !error && probe->status.complete &&
                      probe->status.phase == xjinstaller::FactoryPhase::Complete &&
                      probe->status.activation_attempted && probe->status.activation_durable &&
                      !probe->status.io_failed && !probe->status.quarantined, error);
    }
    if (ready)
    {
        int error = block_access_claim(probe->target_extent, true, &probe->released_parent_test);
        ready = check("closed-parent-released", !error, error);
        if (ready)
        {
            BlockAccessToken overlap = 0;
            error = block_access_claim(probe->target_extent, true, &overlap);
            check("ordinary-same-owner-alias-refused", error == -EBUSY && !overlap, error);
            check("readback-primary-gpt", vfs_read(probe->target, probe->sector, 512, 512) == 512 &&
                  !memcmp(probe->sector, "EFI PART", 8) &&
                  !memcmp(probe->sector + 56, probe->options.identities.disk, 16));
            error = block_access_release(probe->released_parent_test);
            if (!error) probe->released_parent_test = 0;
            check("probe-lease-release", !error, error);
        }
    }
    if (!ready && !failures) check("worker-completion", false);
    write_serial_fmt("NATIVE_INSTALLER_WINDOW DONE %s bus=%s checks=%u failures=%u\n",
                     failures ? "FAIL" : "PASS", Bus, checks, failures);
    power_shutdown(EFI_ST, EFI_BC);
}

} // namespace

void native_installer_mount_probe()
{
    real_mount_root();
    size_t id = create_kernel_thread(reinterpret_cast<void *>(worker), NULL,
                                    (char *)"native-installer-window", NULL);
    if (int64_t(id) < 0) write_serial_string("NATIVE_INSTALLER_WINDOW FAIL kernel-worker-create\n");
}
