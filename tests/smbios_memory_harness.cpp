// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "../special/smbios_memory.h"
#include "smbios_format_memory.inc"

static std::vector<uint8_t> table;

static uint8_t *append_record(uint8_t type, uint8_t length)
{
    size_t offset = table.size();
    table.resize(offset + length + 2, 0);
    uint8_t *record = table.data() + offset;
    record[0] = type;
    record[1] = length;
    return record;
}

static void append_array(uint16_t handle, uint8_t use)
{
    uint8_t *record = append_record(16, 0x0f);
    memcpy(record + 2, &handle, sizeof(handle));
    record[5] = use;
}

static void append_device(uint16_t handle, uint16_t array_handle, uint16_t size, uint8_t memory_type,
                          uint32_t extended_size_mib = 0, uint8_t length = 0x20)
{
    uint8_t *record = append_record(17, length);
    memcpy(record + 2, &handle, sizeof(handle));
    memcpy(record + 4, &array_handle, sizeof(array_handle));
    memcpy(record + 0x0c, &size, sizeof(size));
    record[0x12] = memory_type;
    if (length >= 0x20) memcpy(record + 0x1c, &extended_size_mib, sizeof(extended_size_mib));
}

static void append_end_marker()
{
    append_record(127, 4);
}

int main()
{
    append_array(0x100, 3);
    append_array(0x200, 2);
    append_device(0x300, 0x100, 8192, 0x13);
    append_device(0x301, 0x100, 0x7fff, 0x1a, 16384);
    append_device(0x302, 0x100, 0x8001, 0x13);
    append_device(0x303, 0x100, 4096, 0x1f);
    append_device(0x304, 0x200, 4096, 0x13);
    append_end_marker();

    const uint64_t installed_kib = 8192ULL * 1024 + 16384ULL * 1024 + 1;
    assert(smbios_memory::sum_system_devices({table.data(), table.size()}, true) == installed_kib);
    assert(smbios_memory::sum_system_devices({table.data(), table.size()}, false) == installed_kib);

    std::vector<uint8_t> missing_end_marker(table.begin(), table.end() - 6);
    assert(smbios_memory::sum_system_devices({missing_end_marker.data(), missing_end_marker.size()}, true) == 0);

    table.clear();
    append_array(0x100, 3);
    append_device(0x300, 0x100, 0x7fff, 0x13, 4096, 0x15);
    append_end_marker();
    assert(smbios_memory::sum_system_devices({table.data(), table.size()}, true) == 0);

    table.clear();
    append_array(0x100, 3);
    append_device(0x300, 0x100, 0x7fff, 0x13, 0x80001000);
    append_end_marker();
    assert(smbios_memory::sum_system_devices({table.data(), table.size()}, true) == 0);

    char output[32];
    ctrlmenu_format_memory(output, sizeof(output), 1, true);
    assert(strcmp(output, "0.1 MB") == 0);
    ctrlmenu_format_memory(output, sizeof(output), 1025, true);
    assert(strcmp(output, "1.1 MB") == 0);
    ctrlmenu_format_memory(output, sizeof(output), 7867ULL * 1024, true);
    assert(strcmp(output, "7867.0 MB") == 0);
    ctrlmenu_format_memory(output, sizeof(output), 1048577, false);
    assert(strcmp(output, "1.1 GB") == 0);

    puts("SMBIOS and control-center memory checks passed");
    return 0;
}
