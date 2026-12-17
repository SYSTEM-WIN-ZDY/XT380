// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include <usb_boot_diagnostics.h>
#include "root_binding.h"
#include "partition_types.inc"

struct device_t { size_t sector_size = 512, size = 0; unsigned flag = 1, type = 1; char drive_name[64] = "nvme0"; };
struct vfs_node {};
using vfs_node_t = vfs_node *;
static constexpr unsigned DEVICE_BLOCK = 1, VFS_STATUS_SUCCESS = 0;
static constexpr uint64_t BOOT_FLAG_BOUND_ROOT = 1ULL << 8;
static constexpr uint64_t BOOT_FLAG_ESP_KERNEL_VERIFIED = 1ULL << 10;
struct BOOT_CONFIG { uint64_t boot_flags; XJ_ROOT_BINDING root_binding; };
static BOOT_CONFIG configuration;
static BOOT_CONFIG *EFI_BC = &configuration;
static vfs_node root_node;
static vfs_node_t rootdir = &root_node;
static partition_t partitions[MAX_PARTITIONS_NUM];
static size_t partition_num;
#include "partition_identity.inc"
static PartitionGptIdentity partition_gpt_disks[256];
static bool partition_inventory_complete = true;
static device_t devices[256];
static std::vector<uint8_t> disk;
static unsigned native_mounts, esp_kernel_mounts, fat32_mounts, legacy_mounts, legacy_probes, fallback_calls, writes;
static int adapter_error;
static std::string mounted_path;
static device_t *get_device(size_t index) { return index < 256 && devices[index].flag ? &devices[index] : nullptr; }
static void pr_info(const char *, ...) {}
static void pr_debug(const char *, ...) {}
static void pr_warn(const char *, ...) {}
static void write_serial_string(const char *) {}
static void delay_ms_hp(unsigned) {}
static size_t vfs_read(vfs_node_t, void *output, size_t offset, size_t bytes)
{
    if (offset > disk.size() || bytes > disk.size() - offset) return 0;
    memcpy(output, disk.data() + offset, bytes);
    return bytes;
}
static bool root_probe_partition(const char *) { ++legacy_probes; return true; }
static bool mount_named_root_fallback() { ++fallback_calls; return false; }
static int vfs_mount(const char *, vfs_node_t) { ++legacy_mounts; return VFS_STATUS_SUCCESS; }
struct RootHalt {};
static std::vector<std::string> root_phases;
namespace boot_debug { static void root_status(const char *phase, int, uint64_t, uint64_t) { root_phases.emplace_back(phase); } }
static bool usb_diagnostics_available;
bool xhci_boot_diagnostics(UsbBootDiagnostics *output)
{
    if (!usb_diagnostics_available) return false;
    *output = {};
    output->ports = 12;
    output->connected = 1;
    output->last.port = 3;
    output->last.stage = UsbBootStage::Address;
    output->last.first_error = -ETIMEDOUT;
    return true;
}
[[noreturn]] static void root_mount_halt() { throw RootHalt{}; }
static int ext4fs_mount_bound_root(const char *path, const XJ_ROOT_BINDING *binding)
{
    ++native_mounts;
    mounted_path = path;
    assert(binding == &EFI_BC->root_binding);
    assert(xj_root_binding_kernel_bytes(binding) == 12345 && xj_root_binding_kernel_crc32c(binding) == 0x12345678);
    if (adapter_error) return adapter_error;
    for (unsigned i = 0; i < 16; ++i)
        if (xj_root_binding_ext4_uuid(binding)[i] != i + 1) return -EXDEV;
    return 0;
}

static int ext4fs_mount_bound_root_from_esp(const char *path, const XJ_ROOT_BINDING *binding)
{
    ++esp_kernel_mounts;
    return ext4fs_mount_bound_root(path, binding);
}

static int fatfs_mount_bound_root(const char *path, const XJ_ROOT_BINDING *binding)
{
    ++fat32_mounts;
    return ext4fs_mount_bound_root(path, binding);
}
#include "partition_production.inc"

static std::vector<uint8_t> original;
static void set32(uint8_t *bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) bytes[i] = uint8_t(value >> (8 * i));
}
static void seal_binding() { set32(configuration.root_binding.bytes + 92,
                                  xj_root_binding_crc32c(configuration.root_binding.bytes, 92)); }
static void initialize()
{
    disk = original;
    partition_num = 0;
    memset(partitions, 0, sizeof(partitions));
    memset(partition_gpt_disks, 0, sizeof(partition_gpt_disks));
    partition_inventory_complete = true;
    memset(&configuration, 0, sizeof(configuration));
    configuration.boot_flags = BOOT_FLAG_BOUND_ROOT;
    auto *binding = configuration.root_binding.bytes;
    memcpy(binding, "XJROOT01", 8);
    set32(binding + 8, 1);
    set32(binding + 12, 96);
    memcpy(binding + 16, disk.data() + 568, 16);
    memcpy(binding + 32, disk.data() + 1040, 16);
    memcpy(binding + 48, disk.data() + 1168, 16);
    for (unsigned i = 0; i < 16; ++i) binding[64 + i] = uint8_t(i + 1);
    set32(binding + 80, 12345);
    set32(binding + 88, 0x12345678);
    seal_binding();
    devices[0].size = disk.size();
    devices[0].flag = 1;
    assert(parser_block_device(rootdir, devices[0], 0));
    assert(partition_num == 2 && partition_gpt_disks[0].seen && partition_gpt_disks[0].complete);
    native_mounts = legacy_mounts = legacy_probes = fallback_calls = writes = 0;
    esp_kernel_mounts = fat32_mounts = 0;
    adapter_error = 0;
    mounted_path.clear();
    root_phases.clear();
    usb_diagnostics_available = false;
}
static void refused(bool reaches_adapter = false)
{
    bool halted = false;
    try { mount_root(); } catch (RootHalt) { halted = true; }
    assert(halted && native_mounts == unsigned(reaches_adapter));
    assert(!legacy_mounts && !legacy_probes && !fallback_calls && !writes);
}
static void identities_and_no_fallback()
{
    initialize();
    assert(partition_crc32("123456789", 9, false) == 0xcbf43926U);
    mount_root();
    assert(native_mounts == 1 && mounted_path == "/dev/nvme0p0" && !legacy_probes && !legacy_mounts);
    initialize();
    std::swap(partitions[0], partitions[1]);
    mount_root();
    assert(native_mounts == 1 && mounted_path == "/dev/nvme0p1");
    initialize(); configuration.root_binding.bytes[92] ^= 1; refused();
    initialize(); configuration.root_binding.bytes[16] ^= 1; seal_binding(); refused();
    assert(root_phases[root_phases.size() - 2] == "bound disk not detected");
    initialize(); partitions[0].unique_partition_guid[0] ^= 1; refused();
    assert(root_phases[root_phases.size() - 2] == "bound system partition absent");
    initialize(); partitions[1].unique_partition_guid[0] ^= 1; refused();
    assert(root_phases[root_phases.size() - 2] == "bound EFI partition absent");
    initialize(); configuration.root_binding.bytes[16] ^= 1; seal_binding(); usb_diagnostics_available = true; refused();
    const auto &usb_phase = root_phases[root_phases.size() - 2];
    assert(usb_phase.find("disk absent; USB 1/12 p3 address rc=-110") == 0);
    initialize(); partition_gpt_disks[1] = partition_gpt_disks[0]; refused(); // Empty cloned GPT disk.
    initialize(); partitions[2] = partitions[0]; partitions[2].vdisk_id = 1; ++partition_num; refused();
    initialize(); partitions[2] = partitions[1]; partitions[2].vdisk_id = 1; ++partition_num; refused();
    initialize(); partitions[1].vdisk_id = 1; refused();
    initialize(); partitions[0].partition_type_guid[0] ^= 1; refused();
    initialize(); partitions[1].partition_type_guid[0] ^= 1; refused();
    initialize(); partitions[0].disk_guid[0] ^= 1; refused();
    initialize(); partition_inventory_complete = false; refused();
    initialize(); partition_gpt_disks[1].seen = true; refused();
    initialize(); memset(configuration.root_binding.bytes + 64, 0, 16); seal_binding(); refused();
    initialize(); configuration.root_binding.bytes[64] ^= 1; seal_binding(); refused(true);
    initialize(); adapter_error = -EIO; refused(true);
    initialize(); devices[0].flag = 0; refused();
    initialize(); configuration.boot_flags = 0; mount_root();
    assert(legacy_probes == 1 && legacy_mounts == 1 && !native_mounts);
}

static void shared_esp_and_adapter_selection()
{
    initialize();
    configuration.boot_flags |= BOOT_FLAG_ESP_KERNEL_VERIFIED;
    mount_root();
    assert(native_mounts == 1 && esp_kernel_mounts == 1 && !fat32_mounts);

    // A different, fully inventoried GPT disk can supply the uniquely bound
    // ESP. Its own disk identity must match; the root stays on disk zero.
    initialize();
    partition_gpt_disks[1] = partition_gpt_disks[0];
    partition_gpt_disks[1].disk_guid[0] ^= 0x80;
    partitions[1].vdisk_id = 1;
    memcpy(partitions[1].disk_guid, partition_gpt_disks[1].disk_guid, 16);
    mount_root();
    assert(native_mounts == 1 && mounted_path == "/dev/nvme0p0" && !esp_kernel_mounts && !fat32_mounts);
    partitions[1].disk_guid[0] ^= 1;
    native_mounts = 0;
    refused();
}
static void reseal_gpt()
{
    auto *header = reinterpret_cast<GPT_DPT *>(disk.data() + 512);
    header->partition_entry_array_crc32 = partition_crc32(disk.data() + 1024, 128 * 128, false);
    header->header_crc32 = partition_crc32(header, header->header_size, true);
}
static void inventory_integrity()
{
    initialize();
    disk[450] = 0x0c; // Hybrid MBR must not hide its actual GPT identities.
    partition_num = 0;
    assert(parser_block_device(rootdir, devices[0], 0));
    assert(partition_num == 2 && partition_gpt_disks[0].complete);
    initialize(); disk[528] ^= 1; partition_num = 0;
    assert(parser_block_device(rootdir, devices[0], 0));
    assert(!partition_gpt_disks[0].complete); refused();
    initialize(); disk[1024 + 56] ^= 1; partition_num = 0;
    assert(parser_block_device(rootdir, devices[0], 0)); refused();
    initialize();
    auto *esp = reinterpret_cast<GPT_DPTE *>(disk.data() + 1152);
    esp->starting_lba = 700;
    reseal_gpt(); partition_num = 0;
    assert(parser_block_device(rootdir, devices[0], 0)); refused();
    initialize();
    memset(disk.data() + 1040, 0, 16); reseal_gpt(); partition_num = 0;
    assert(parser_block_device(rootdir, devices[0], 0)); refused();
    initialize();
    memcpy(disk.data() + 1168, disk.data() + 1040, 16); reseal_gpt(); partition_num = 0;
    assert(parser_block_device(rootdir, devices[0], 0)); refused();
    initialize();
    memset(disk.data() + 1024, 0, 128 * 128); reseal_gpt();
    assert(parser_block_device(rootdir, devices[0], 1));
    assert(partition_gpt_disks[1].seen && partition_gpt_disks[1].complete);
    refused(); // An independently parsed empty GPT clone still makes disk GUID ambiguous.
}
static void larger_removable_media()
{
    for (unsigned corruption = 0; corruption < 5; ++corruption)
    {
        initialize();
        auto *primary = reinterpret_cast<GPT_DPT *>(disk.data() + 512);
        memcpy(disk.data() + 991 * 512, disk.data() + 1024, 128 * 128);
        auto *backup = reinterpret_cast<GPT_DPT *>(disk.data() + 1023 * 512);
        memcpy(backup, primary, sizeof(*backup));
        backup->my_lba = 1023;
        backup->alternate_lba = 1;
        backup->partition_entry_lba = 991;
        backup->header_crc32 = partition_crc32(backup, backup->header_size, true);
        if (corruption == 1) backup->header_crc32 ^= 1;
        if (corruption == 2) disk[991 * 512 + 56] ^= 1;
        if (corruption == 3)
        {
            backup->disk_guid[0] ^= 1;
            backup->header_crc32 = partition_crc32(backup, backup->header_size, true);
        }
        if (corruption == 4) memset(backup, 0, sizeof(*backup));
        disk.resize(4096 * 512, 0); // Same image, larger USB capacity; no host GPT repair.
        devices[0].size = disk.size();
        partition_num = 0;
        assert(parser_block_device(rootdir, devices[0], 0));
        assert(partition_gpt_disks[0].complete == (corruption == 0));
        if (!corruption)
        {
            const auto unchanged = disk;
            mount_root();
            assert(native_mounts == 1 && disk == unchanged && !writes && !legacy_mounts);
        }
        else refused();
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::ifstream input(argv[1], std::ios::binary);
    original.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    assert(original.size() == 1024 * 512);
    identities_and_no_fallback();
    shared_esp_and_adapter_selection();
    inventory_integrity();
    larger_removable_media();
    std::puts("actual GPT inventory/bound root selector/no-fallback: passed");
}
