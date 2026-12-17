#pragma once

#include <efi/efi.h>
#include <mm/boot_memory.h>
#include <mm/hhdm.h>

namespace smbios_memory
{
constexpr uint64_t max_table_bytes = 16ULL * 1024 * 1024;
static uint8_t system_memory_arrays[65536 / 8];

struct ByteSpan
{
    const uint8_t *data;
    uint64_t size;
};

inline bool is_firmware_data(uint32_t type)
{
    return type == EfiRuntimeServicesData || type == EfiBootServicesData ||
           type == EfiACPIReclaimMemory || type == EfiACPIMemoryNVS;
}

// Use the map already validated by init_frame and verify the direct mapping before reading.
inline ByteSpan mapped_firmware_bytes(const boot_memory::MapView &map, uint64_t address, uint64_t size)
{
    constexpr uint64_t direct_map_bytes = 1ULL << 47;
    constexpr uint64_t page_bytes = boot_memory::page_bytes;
    if (!map.descriptor_bytes || !address || address >= direct_map_bytes || !size || size > direct_map_bytes - address)
        return {};

    const uint64_t limit = address + size;
    uint64_t end = address;
    while (end < limit)
    {
        const uint64_t previous = end;
        for (uint64_t i = 0; i < map.map_bytes / map.descriptor_bytes; ++i)
        {
            boot_memory::Descriptor descriptor;
            if (!boot_memory::descriptor_at(map, i, &descriptor)) return {};
            uint64_t region_end = descriptor.physical_start + descriptor.pages * page_bytes;
            if (end < descriptor.physical_start || end >= region_end) continue;
            if (is_firmware_data(descriptor.type)) end = region_end < limit ? region_end : limit;
            break;
        }
        if (end == previous) break;
    }
    if (end == address) return {};

    const auto *data = static_cast<const uint8_t *>(phys_to_virt(address));
    if (page_virt_to_phys(reinterpret_cast<uintptr_t>(data)) != address) return {};
    for (uint64_t page = (address & ~(page_bytes - 1)) + page_bytes; page < end; page += page_bytes)
    {
        if (page_virt_to_phys(reinterpret_cast<uintptr_t>(phys_to_virt(page))) != page)
        {
            end = page;
            break;
        }
    }
    return {data, end - address};
}

template <typename T> inline T little_endian(const uint8_t *bytes)
{
    // The firmware fields may be unaligned. The x86-64 target is little-endian.
    T value;
    __builtin_memcpy(&value, bytes, sizeof(value));
    return value;
}

inline bool valid_checksum(const uint8_t *bytes, unsigned size)
{
    uint8_t checksum = 0;
    for (unsigned i = 0; i < size; ++i) checksum += bytes[i];
    return checksum == 0;
}

template <typename Visit> inline bool visit_records(ByteSpan table, bool require_end_marker, Visit visit)
{
    uint64_t offset = 0;
    while (offset < table.size)
    {
        if (table.size - offset < 6) return false;
        const auto *record = table.data + offset;
        unsigned length = record[1];
        if (length < 4 || length > table.size - offset - 2) return false;

        // The formatted record is followed by strings and a double NUL.
        uint64_t next = offset + length;
        while (next + 1 < table.size && (table.data[next] || table.data[next + 1])) ++next;
        if (next + 1 >= table.size) return false;
        if (record[0] == 127) return length == 4;
        if (!visit(record, length)) return false;
        offset = next + 2;
    }
    return !require_end_marker;
}

inline uint64_t sum_system_devices(ByteSpan table, bool require_end_marker)
{
    // Type 17 can describe video or cache devices too. Index the system-memory Type 16 handles.
    // This inventory runs during boot, so keep its 8 KiB handle map out of the early boot stack.
    __builtin_memset(system_memory_arrays, 0, sizeof(system_memory_arrays));
    if (!visit_records(table, require_end_marker, [&](const uint8_t *record, unsigned length) {
            if (record[0] != 16) return true;
            if (length < 0x0f) return false;
            uint16_t handle = little_endian<uint16_t>(record + 2);
            if (record[5] == 3) system_memory_arrays[handle / 8] |= 1U << (handle % 8);
            return true;
        }))
        return 0;

    uint64_t total_kib = 0;
    if (!visit_records(table, require_end_marker, [&](const uint8_t *record, unsigned length) {
            if (record[0] != 17) return true;
            if (length < 0x15) return false;
            uint16_t handle = little_endian<uint16_t>(record + 4);
            // Logical devices reuse capacity already counted in physical devices.
            if (!(system_memory_arrays[handle / 8] & (1U << (handle % 8))) || record[0x12] == 0x1f)
                return true;

            uint16_t size = little_endian<uint16_t>(record + 0x0c);
            if (!size) return true;
            if (size == 0xffff || size == 0x8000) return false;
            uint64_t capacity_kib;
            if (size == 0x7fff)
            {
                if (length < 0x20) return false;
                uint32_t size_mib = little_endian<uint32_t>(record + 0x1c);
                if (!size_mib || (size_mib & 0x80000000U)) return false;
                capacity_kib = uint64_t(size_mib) * 1024;
            }
            else
            {
                capacity_kib = (size & 0x8000) ? (size & 0x7fff) : uint64_t(size) * 1024;
            }
            if (capacity_kib > ~uint64_t(0) - total_kib) return false;
            total_kib += capacity_kib;
            return true;
        }))
        return 0;
    return total_kib;
}

inline uint64_t read_entry(const boot_memory::MapView &map, uint64_t address, bool smbios3)
{
    const unsigned min_entry_size = smbios3 ? 0x18 : 0x1f;
    auto entry = mapped_firmware_bytes(map, address, min_entry_size);
    if (entry.size != min_entry_size) return 0;
    const auto *data = entry.data;

    if (smbios3)
    {
        if (__builtin_memcmp(data, "_SM3_", 5) || data[6] < min_entry_size) return 0;
        entry = mapped_firmware_bytes(map, address, data[6]);
        if (entry.size != data[6] || !valid_checksum(data, data[6])) return 0;
        uint64_t table_size = little_endian<uint32_t>(data + 0x0c);
        uint64_t table_address = little_endian<uint64_t>(data + 0x10);
        // SMBIOS 3 supplies an upper bound. Type 127 marks the actual end.
        if (table_size > max_table_bytes) table_size = max_table_bytes;
        return sum_system_devices(mapped_firmware_bytes(map, table_address, table_size), true);
    }

    // A published SMBIOS 2.1 entry point may report 0x1e instead of 0x1f.
    bool legacy_length = data[5] == 0x1e && data[6] == 2 && data[7] == 1;
    if (__builtin_memcmp(data, "_SM_", 4) || (data[5] != min_entry_size && !legacy_length) ||
        !valid_checksum(data, data[5]) || __builtin_memcmp(data + 0x10, "_DMI_", 5) ||
        !valid_checksum(data + 0x10, 0x0f))
        return 0;
    uint64_t table_size = little_endian<uint16_t>(data + 0x16);
    auto table = mapped_firmware_bytes(map, little_endian<uint32_t>(data + 0x18), table_size);
    return table.size == table_size ? sum_system_devices(table, false) : 0;
}

inline uint64_t installed_kib(const EFI_SYSTEM_TABLE &system, const boot_memory::MapView &map, uint64_t minimum_kib)
{
    constexpr EFI_GUID guid3 = {0xf2fd1544, 0x9794, 0x4a2c, {0x99, 0x2e, 0xe5, 0xbb, 0xcf, 0x20, 0xe3, 0x94}};
    constexpr EFI_GUID guid2 = {0xeb9d2d31, 0x2d88, 0x11d3, {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}};
    if (!system.NumberOfTableEntries || system.NumberOfTableEntries > max_table_bytes / sizeof(EFI_CONFIGURATION_TABLE))
        return 0;
    uint64_t config_bytes = system.NumberOfTableEntries * sizeof(EFI_CONFIGURATION_TABLE);
    uint64_t config_address = reinterpret_cast<uintptr_t>(system.ConfigurationTable);
    auto configuration = mapped_firmware_bytes(map, config_address, config_bytes);
    if (configuration.size != config_bytes) return 0;
    uint64_t entry3 = 0;
    uint64_t entry2 = 0;
    for (uint64_t i = 0; i < system.NumberOfTableEntries; ++i)
    {
        EFI_CONFIGURATION_TABLE table;
        __builtin_memcpy(&table, configuration.data + i * sizeof(table), sizeof(table));
        if (!__builtin_memcmp(&table.VendorGuid, &guid3, sizeof(guid3)))
            entry3 = reinterpret_cast<uintptr_t>(table.VendorTable);
        else if (!__builtin_memcmp(&table.VendorGuid, &guid2, sizeof(guid2)))
            entry2 = reinterpret_cast<uintptr_t>(table.VendorTable);
    }

    // A full installed-memory inventory cannot be smaller than conventional RAM.
    uint64_t size = read_entry(map, entry3, true);
    if (size && size >= minimum_kib) return size;
    size = read_entry(map, entry2, false);
    return size >= minimum_kib ? size : 0;
}
} // namespace smbios_memory
