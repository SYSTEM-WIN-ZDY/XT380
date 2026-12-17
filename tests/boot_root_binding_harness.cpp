// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/include/efi/root_binding.h"
#include "../OpenXJ380/include/efi/installer_handoff.h"
#include "../OpenXJ380/include/installer/payloads.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using UINT8 = uint8_t;
using UINT32 = uint32_t;
using UINT64 = uint64_t;
using UINTN = uint64_t;
using EFI_STATUS = uint64_t;
using CHAR16 = wchar_t;
constexpr EFI_STATUS EFI_SUCCESS = 0, EFI_INVALID_PARAMETER = 2, EFI_DEVICE_ERROR = 7,
                     EFI_NOT_FOUND = 14, EFI_COMPROMISED_DATA = 33;
constexpr unsigned EFI_OPEN_PROTOCOL_GET_PROTOCOL = 2;
#define EFI_ERROR(status) ((status) != EFI_SUCCESS)
#define MAX_CPU_NUM 256
#pragma pack(push, 1)
struct MEMORY_MAP { UINTN MapSize; void *Buffer; UINTN MapKey, DescriptorSize; UINT32 DescriptorVersion; };
#pragma pack(pop)
#include "binding_config_production.inc"

struct EFI_GUID { uint32_t first; uint16_t second, third; uint8_t tail[8]; };
struct EFI_FILE_PROTOCOL
{
    EFI_STATUS (*Read)(EFI_FILE_PROTOCOL *, UINTN *, void *);
    EFI_STATUS (*Close)(EFI_FILE_PROTOCOL *);
};
struct LoadedImage
{
    void *DeviceHandle;
    void *ImageBase = reinterpret_cast<void *>(0x300000);
    uint64_t ImageSize = 4096;
};
struct BootServices
{
    EFI_STATUS (*OpenProtocol)(void *, EFI_GUID *, void **, void *, void *, unsigned);
};
static void *IM = reinterpret_cast<void *>(0x1234);
static LoadedImage loaded_image{reinterpret_cast<void *>(0x5678)};
static LoadedImage *LIP = &loaded_image;
static std::map<std::wstring, std::vector<uint8_t>> files;
static std::vector<uint8_t> device_path;
static EFI_STATUS open_error, size_error, read_error, close_error, path_error;
static bool short_read;
static unsigned closes, descriptor_reads, kernel_reads, installer_reads;
static const std::vector<uint8_t> *opened_bytes;
static EFI_STATUS fake_read(EFI_FILE_PROTOCOL *, UINTN *size, void *buffer)
{
    ++descriptor_reads;
    if (read_error) return read_error;
    assert(*size <= opened_bytes->size());
    if (short_read) --*size;
    std::memcpy(buffer, opened_bytes->data(), *size);
    return EFI_SUCCESS;
}
static EFI_STATUS fake_close(EFI_FILE_PROTOCOL *) { ++closes; return close_error; }
static EFI_FILE_PROTOCOL fake_file{fake_read, fake_close};
static EFI_STATUS open_boot_file(EFI_FILE_PROTOCOL *, const CHAR16 *path, EFI_FILE_PROTOCOL **result)
{
    if (open_error) return open_error;
    auto found = files.find(path);
    if (found == files.end()) return EFI_NOT_FOUND;
    opened_bytes = &found->second;
    *result = &fake_file;
    return EFI_SUCCESS;
}
static EFI_STATUS boot_file_size(EFI_FILE_PROTOCOL *, UINTN *size)
{
    *size = opened_bytes->size();
    return size_error;
}
static EFI_STATUS boot_file_exists(EFI_FILE_PROTOCOL *, const CHAR16 *path)
{
    return files.count(path) ? EFI_SUCCESS : EFI_NOT_FOUND;
}
static void xmemset(void *buffer, int value, size_t size) { std::memset(buffer, value, size); }
static EFI_STATUS open_protocol(void *handle, EFI_GUID *guid, void **result, void *image, void *, unsigned attributes)
{
    assert(handle == loaded_image.DeviceHandle && image == IM && attributes == EFI_OPEN_PROTOCOL_GET_PROTOCOL);
    assert(guid->first == 0x09576e91 && guid->second == 0x6d3f && guid->third == 0x11d2);
    if (path_error) return path_error;
    *result = device_path.empty() ? nullptr : device_path.data();
    return EFI_SUCCESS;
}
static BootServices services{open_protocol};
static BootServices *BS = &services;
#include "binding_production.inc"

struct BootHalt {};
static std::string serial;
static UINT64 BootMenuFlags;
static void write_serial_string(const char *message)
{
    serial += message;
    if (std::strstr(message, "Stop.")) throw BootHalt{};
}
static void boot_puts(const wchar_t *) {}
static void boot_status(const char *) {}
static EFI_STATUS read_boot_file(EFI_FILE_PROTOCOL *, const CHAR16 *path, void **buffer, UINTN *size)
{
    if (std::wstring(path) == L"\\system\\kernel.krl") ++kernel_reads;
    if (std::wstring(path) == L"\\installer\\installer-kernel.elf") ++installer_reads;
    auto found = files.find(path);
    if (found == files.end()) return EFI_NOT_FOUND;
    *buffer = found->second.data();
    *size = found->second.size();
    return EFI_SUCCESS;
}
// File/provenance service doubles for the binding-selection policy test.
// Actual page allocation and protocol matching are covered independently by
// test_installer_loader.py, which extracts both production loader helper blocks.
struct BOOT_PACKAGE_DIAGNOSTIC {};
static void boot_package_report(const char *, EFI_STATUS, const BOOT_PACKAGE_DIAGNOSTIC *) {}
static EFI_STATUS read_boot_package(EFI_FILE_PROTOCOL *root, const CHAR16 *path, void **buffer, UINTN *size,
                                     XJ_INSTALLER_PACKAGE_SPAN *span, UINT64 already, BOOT_PACKAGE_DIAGNOSTIC *)
{
    EFI_STATUS status = read_boot_file(root, path, buffer, size);
    if (!EFI_ERROR(status))
        *span = {already ? 0x200000ULL : 0x100000ULL, *size, (*size + 4095) / 4096};
    return status;
}
static void boot_installer_capture_source(XJ_INSTALLER_SOURCE *source)
{
    *source = {};
    source->status = XJ_INSTALLER_SOURCE_UNSUPPORTED;
}
#include "binding_package_magic_production.inc"
struct BootResult { int bound, installer; XJ_ROOT_BINDING binding; };
static BootResult select_kernel()
{
    EFI_FILE_PROTOCOL *root = &fake_file;
    EFI_STATUS status;
    void *kernel_buffer = nullptr, *installer_root_buffer = nullptr, *system_payload_buffer = nullptr;
    UINTN kernel_size = 0, installer_root_size = 0, system_payload_size = 0;
    int bound_root_mode = 0, installer_mode = 0, vendor_kernel_mode = 0;
    XJ_ROOT_BINDING root_binding;
    XJ_INSTALLER_HANDOFF installer_handoff{};
#include "binding_select_production.inc"
    return {bound_root_mode, installer_mode, root_binding};
}
static BOOT_CONFIG g_kernel_boot_config;
static void copy_boot_config(const void *BootConfigIn)
{
#include "binding_copy_production.inc"
}

static void put32(uint8_t *bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) bytes[i] = value >> (8 * i);
}
static void put64(uint8_t *bytes, uint64_t value)
{
    put32(bytes, value);
    put32(bytes + 4, value >> 32);
}
static void seal(XJ_ROOT_BINDING &binding)
{
    put32(binding.bytes + 92, xj_root_binding_crc32c(binding.bytes, 92));
}
static XJ_ROOT_BINDING make_binding(const std::vector<uint8_t> &kernel)
{
    XJ_ROOT_BINDING binding{};
    std::memcpy(binding.bytes, "XJROOT01", 8);
    put32(binding.bytes + 8, 1);
    put32(binding.bytes + 12, 96);
    for (unsigned i = 16; i < 80; ++i) binding.bytes[i] = i;
    put64(binding.bytes + 80, kernel.size());
    put32(binding.bytes + 88, xj_root_binding_crc32c(kernel.data(), kernel.size()));
    seal(binding);
    return binding;
}
static std::vector<uint8_t> make_path(const XJ_ROOT_BINDING &binding)
{
    // Unrelated PCI node, then GPT hard-drive node and the mandatory end node.
    std::vector<uint8_t> path(6 + 42 + 4, 0);
    path[0] = 1; path[1] = 1; path[2] = 6;
    auto node = path.data() + 6;
    node[0] = 4; node[1] = 1; node[2] = 42;
    put32(node + 4, 1); put64(node + 8, 2048); put64(node + 16, 65536);
    std::memcpy(node + 24, xj_root_binding_esp_guid(&binding), 16);
    node[40] = 2; node[41] = 2;
    path[48] = 0x7f; path[49] = 0xff; path[50] = 4;
    return path;
}
static void reset()
{
    files.clear(); serial.clear(); device_path.clear();
    open_error = size_error = read_error = close_error = path_error = EFI_SUCCESS;
    short_read = false;
    closes = descriptor_reads = kernel_reads = installer_reads = 0;
    LIP = &loaded_image; loaded_image.DeviceHandle = reinterpret_cast<void *>(0x5678);
    BootMenuFlags = 0;
}
static XJ_ROOT_BINDING setup_bound()
{
    reset();
    files[L"\\system\\kernel.krl"] = {0x7f, 'E', 'L', 'F', 0x42, 0x33, 0x88};
    auto binding = make_binding(files.at(L"\\system\\kernel.krl"));
    files[L"\\EFI\\XJ380\\root.bin"] = {binding.bytes, binding.bytes + sizeof(binding)};
    device_path = make_path(binding);
    return binding;
}
static void expect_halt(const char *reason)
{
    bool halted = false;
    try { (void)select_kernel(); }
    catch (const BootHalt &) { halted = true; }
    assert(halted && serial.find(reason) != std::string::npos);
    assert(!(BootMenuFlags & BOOT_FLAG_BOUND_ROOT));
}
static void test_crc_and_contract()
{
    static_assert(sizeof(XJ_ROOT_BINDING) == 96 && alignof(XJ_ROOT_BINDING) == 1);
    assert(xj_root_binding_crc32c("123456789", 9) == 0xe3069283);
    assert(xj_root_binding_crc32c(nullptr, 0) == 0);
    auto state = xj_root_binding_crc32c_update(0xffffffff, "1234", 4);
    assert((xj_root_binding_crc32c_update(state, "56789", 5) ^ 0xffffffff) == 0xe3069283);
    auto binding = setup_bound();
    assert(xj_root_binding_valid(&binding));
    assert(xj_root_binding_disk_guid(&binding)[0] == 16 && xj_root_binding_root_guid(&binding)[0] == 32);
    assert(xj_root_binding_esp_guid(&binding)[0] == 48 && xj_root_binding_ext4_uuid(&binding)[0] == 64);
    for (unsigned bit = 0; bit < 96 * 8; ++bit)
    {
        auto corrupt = binding;
        corrupt.bytes[bit / 8] ^= 1U << (bit % 8);
        assert(!xj_root_binding_valid(&corrupt));
    }
    for (unsigned offset : {8U, 12U})
    {
        auto unsupported = binding;
        ++unsupported.bytes[offset]; seal(unsupported);
        assert(!xj_root_binding_valid(&unsupported));
    }
    put64(binding.bytes + 80, 0); seal(binding);
    assert(!xj_root_binding_valid(&binding));
}
static void test_device_path()
{
    auto binding = setup_bound();
    auto path = make_path(binding);
    assert(boot_device_path_matches_root_binding(path.data(), path.size(), &binding));
    for (size_t size = 0; size < path.size(); ++size)
        assert(!boot_device_path_matches_root_binding(path.data(), size, &binding));
    for (unsigned i = 0; i < 16; ++i)
    {
        auto bad = path; bad[6 + 24 + i] ^= 1;
        assert(!boot_device_path_matches_root_binding(bad.data(), bad.size(), &binding));
    }
    for (unsigned offset : {2U, 8U, 46U, 47U, 49U, 50U})
    {
        auto bad = path; bad[offset] = 0;
        assert(!boot_device_path_matches_root_binding(bad.data(), bad.size(), &binding));
    }
    auto duplicate = path;
    duplicate.insert(duplicate.begin() + 48, path.begin() + 6, path.begin() + 48);
    assert(!boot_device_path_matches_root_binding(duplicate.data(), duplicate.size(), &binding));
    assert(!boot_device_path_matches_root_binding(nullptr, 0, &binding));
}
static void test_selection_policy()
{
    auto binding = setup_bound();
    auto result = select_kernel();
    assert(result.bound && !result.installer && (BootMenuFlags & BOOT_FLAG_BOUND_ROOT));
    assert(!std::memcmp(&result.binding, &binding, 96));
    assert(closes == 1 && descriptor_reads == 1 && kernel_reads == 1 && installer_reads == 0);
    assert(!(BootMenuFlags & BOOT_FLAG_ESP_KERNEL_VERIFIED));

    setup_bound();
    files[L"\\EFI\\XJ380\\kernel.krl"] = files.at(L"\\system\\kernel.krl");
    files.erase(L"\\system\\kernel.krl");
    result = select_kernel();
    assert(result.bound && (BootMenuFlags & BOOT_FLAG_ESP_KERNEL_VERIFIED));
    setup_bound();
    files[L"\\EFI\\XJ380\\kernel.krl"] = {0x7f,'E','L','F','!'};
    expect_halt("kernel length or CRC32C mismatch");
    assert(!(BootMenuFlags & BOOT_FLAG_ESP_KERNEL_VERIFIED));

    // Descriptor or EFI path errors may never fall through to an installer or
    // a nearby legacy root, including a well-formed descriptor copied to an ESP.
    for (unsigned kind = 0; kind < 11; ++kind)
    {
        setup_bound();
        files[L"\\system\\activept.cfk"] = {1};
        files[L"\\installer\\installer-kernel.elf"] = {1};
        if (kind == 0) files[L"\\EFI\\XJ380\\root.bin"][0] ^= 1;
        if (kind == 1) files[L"\\EFI\\XJ380\\root.bin"].pop_back();
        if (kind == 2) files[L"\\EFI\\XJ380\\root.bin"].push_back(0);
        if (kind == 3) short_read = true;
        if (kind == 4) read_error = EFI_DEVICE_ERROR;
        if (kind == 5) size_error = EFI_DEVICE_ERROR;
        if (kind == 6) close_error = EFI_DEVICE_ERROR;
        if (kind == 7) device_path[30] ^= 1;
        if (kind == 8) path_error = EFI_NOT_FOUND;
        if (kind == 9) device_path.clear();
        if (kind == 10) LIP = nullptr;
        expect_halt("Root binding invalid");
        assert(kernel_reads == 0 && installer_reads == 0);
    }
    setup_bound(); open_error = EFI_DEVICE_ERROR;
    expect_halt("Root binding invalid");
    assert(closes == 0);

    setup_bound(); files[L"\\system\\kernel.krl"][2] ^= 1;
    expect_halt("kernel length or CRC32C mismatch");
    setup_bound(); files[L"\\system\\kernel.krl"].push_back(0);
    expect_halt("kernel length or CRC32C mismatch");
    setup_bound(); files.erase(L"\\system\\kernel.krl");
    expect_halt("Kernel Read Failed");

    reset(); files[L"\\system\\kernel.krl"] = {1};
    expect_halt("local legacy system markers missing");
    assert(kernel_reads == 0); // An unbound ESP cannot borrow another volume.
    reset(); files[L"\\system\\activept.cfk"] = {1}; files[L"\\system\\kernel.krl"] = {1};
    result = select_kernel();
    assert(!result.bound && !result.installer && kernel_reads == 1 && BootMenuFlags == 0);
    reset(); files[L"\\installer\\installer-kernel.elf"] = {1};
    files[L"\\installer\\installer-root.pak"] = {'X', 'J', 'P', 'A', 'K', '1', '0', 0};
    files[L"\\installer\\system-payload.pak"] = files[L"\\installer\\installer-root.pak"];
    result = select_kernel();
    assert(!result.bound && result.installer && (BootMenuFlags & BOOT_FLAG_INSTALLER));
    assert(kernel_reads == 0 && (BootMenuFlags & BOOT_FLAG_INSTALLER_HANDOFF));
}
static void test_legacy_copy_boundary()
{
    static_assert(BOOT_CONFIG_LEGACY_BYTES == 2176);
    static_assert(BOOT_CONFIG_LEGACY_BYTES + 96 == __builtin_offsetof(BOOT_CONFIG, installer_handoff));
    static_assert(BOOT_CONFIG_LEGACY_BYTES + 96 + sizeof(XJ_INSTALLER_HANDOFF) ==
                  __builtin_offsetof(BOOT_CONFIG, acpi_rsdp));
    static_assert(__builtin_offsetof(BOOT_CONFIG, acpi_rsdp) + sizeof(uint64_t) == sizeof(BOOT_CONFIG));
    auto old = new unsigned char[BOOT_CONFIG_LEGACY_BYTES];
    std::memset(old, 0x5a, BOOT_CONFIG_LEGACY_BYTES);
    uint64_t flags = BOOT_FLAG_INSTALLER | BOOT_FLAG_VERBOSE;
    std::memcpy(old + __builtin_offsetof(BOOT_CONFIG, boot_flags), &flags, sizeof(flags));
    copy_boot_config(old);
    assert(!std::memcmp(&g_kernel_boot_config, old, BOOT_CONFIG_LEGACY_BYTES));
    XJ_ROOT_BINDING empty{};
    assert(!std::memcmp(&g_kernel_boot_config.root_binding, &empty, sizeof(empty)));
    XJ_INSTALLER_HANDOFF empty_handoff{};
    assert(!std::memcmp(&g_kernel_boot_config.installer_handoff, &empty_handoff, sizeof(empty_handoff)));
    delete[] old;
    // A legacy bound loader allocates exactly prefix + 96 bytes. The new tail
    // must not be touched unless its separate opt-in flag is present.
    auto old_bound = new unsigned char[BOOT_CONFIG_LEGACY_BYTES + sizeof(XJ_ROOT_BINDING)];
    std::memset(old_bound, 0, BOOT_CONFIG_LEGACY_BYTES + sizeof(XJ_ROOT_BINDING));
    flags = BOOT_FLAG_BOUND_ROOT;
    std::memcpy(old_bound + __builtin_offsetof(BOOT_CONFIG, boot_flags), &flags, sizeof(flags));
    XJ_ROOT_BINDING binding = setup_bound();
    std::memcpy(old_bound + BOOT_CONFIG_LEGACY_BYTES, &binding, sizeof(binding));
    copy_boot_config(old_bound);
    assert(!std::memcmp(&g_kernel_boot_config.root_binding, &binding, sizeof(binding)));
    assert(!std::memcmp(&g_kernel_boot_config.installer_handoff, &empty_handoff, sizeof(empty_handoff)));
    delete[] old_bound;
    BOOT_CONFIG current{};
    current.boot_flags = BOOT_FLAG_BOUND_ROOT;
    current.root_binding = setup_bound();
    copy_boot_config(&current);
    assert(!std::memcmp(&g_kernel_boot_config, &current, sizeof(current)));
    current.boot_flags = BOOT_FLAG_INSTALLER_HANDOFF;
    current.root_binding = {};
    std::memset(&current.installer_handoff, 0x5a, sizeof(current.installer_handoff));
    copy_boot_config(&current);
    assert(!std::memcmp(&g_kernel_boot_config, &current, sizeof(current)));
}
int main()
{
    test_crc_and_contract(); test_device_path(); test_selection_policy(); test_legacy_copy_boundary();
    std::puts("boot root binding production selection, CRC/ESP rejection, and legacy-prefix bounds passed");
}
