#include "../include/installer/payloads.h"
// SPDX-License-Identifier: Apache-2.0
// Real loader helper extraction; host substitutes only firmware/file services.
#define size_t BOOT_SIZE_T
#include <boot.h>
#undef size_t
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

_Static_assert(BOOT_CONFIG_LEGACY_BYTES == 2176, "legacy BOOT_CONFIG prefix changed");
_Static_assert(__builtin_offsetof(BOOT_CONFIG, root_binding) == 2176, "root binding moved");
_Static_assert(sizeof(XJ_ROOT_BINDING) == 96, "disk binding ABI changed");
_Static_assert(BOOT_CONFIG_INSTALLER_HANDOFF_OFFSET == 2272, "handoff offset changed");
_Static_assert(sizeof(XJ_INSTALLER_HANDOFF) == 880, "version 1 handoff ABI changed");

static struct EFI_BOOT_SERVICES services;
static struct EFI_BOOT_SERVICES *BS = &services;
static struct EFI_LOADED_IMAGE_PROTOCOL loaded;
static struct EFI_LOADED_IMAGE_PROTOCOL *LIP = &loaded;
static EFI_HANDLE IM = (void *)1;
static EFI_STATUS open_boot_file(struct EFI_FILE_PROTOCOL *, CHAR16 *, struct EFI_FILE_PROTOCOL **);
static EFI_STATUS boot_file_size(struct EFI_FILE_PROTOCOL *, UINTN *);
static char source_log[8192];
static void write_serial_string(char *text)
{
    assert(strlen(source_log) + strlen(text) < sizeof(source_log));
    strcat(source_log, text);
}
#include "installer_loader_helpers.inc"

struct HostHandle
{
    UINT8 path[512];
    UINTN path_bytes;
    int pci, block;
    BOOT_INSTALLER_BLOCK_MEDIA media;
    BOOT_INSTALLER_BLOCK_IO block_io;
    BOOT_INSTALLER_PCI_IO pci_io;
};
static struct HostHandle handles[5];
static unsigned handle_count;
static unsigned pci_bad_location;
static UINT32 host_class = 0x010601;
static void store16(UINT8 *p, UINT16 value) { p[0] = value; p[1] = value >> 8; }
static void store32(UINT8 *p, UINT32 value) { for (unsigned i = 0; i < 4; ++i) p[i] = value >> (8 * i); }
static void store64(UINT8 *p, UINT64 value) { for (unsigned i = 0; i < 8; ++i) p[i] = value >> (8 * i); }
static UINTN add_node(UINT8 *p, UINTN at, UINT8 type, UINT8 subtype, UINT16 bytes)
{
    p[at] = type; p[at + 1] = subtype; store16(p + at + 2, bytes); return at + bytes;
}
static EFI_STATUS EFIAPI host_get_location(void *self, UINTN *segment, UINTN *bus, UINTN *device, UINTN *function)
{
    assert(self == &handles[0].pci_io);
    *segment = 0; *bus = 3; *device = pci_bad_location ? 6 : 5; *function = 2; return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI host_pci_read(void *self, UINT32 width, UINT32 offset, UINTN count, void *out)
{
    assert(self == &handles[0].pci_io && width == 2 && offset == 8 && count == 1);
    *(UINT32 *)out = host_class << 8; return EFI_SUCCESS;
}
static void prefix(struct HostHandle *handle, const UINT8 *path, UINTN bytes)
{
    memcpy(handle->path, path, bytes); add_node(handle->path, bytes, 127, 255, 4);
    handle->path_bytes = bytes + 4;
}
static void setup_source(int cd)
{
    memset(handles, 0, sizeof(handles)); pci_bad_location = 0; host_class = 0x010601;
    UINT8 path[512] = {0};
    UINTN at = add_node(path, 0, 2, 1, 12); store32(path + 4, 0x0a0341d0);
    at = add_node(path, at, 1, 1, 6); path[16] = 2; path[17] = 5;
    prefix(&handles[0], path, at); handles[0].pci = 1;
    handles[0].pci_io.get_location = host_get_location; handles[0].pci_io.read_config = host_pci_read;
    at = add_node(path, at, 3, 0x12, 10); store16(path + 22, 4); store16(path + 24, 0xffff);
    prefix(&handles[1], path, at); handles[1].block = 1;
    handles[1].media.present = 1; handles[1].media.read_only = cd;
    handles[1].media.block_size = cd ? 2048 : 512;
    handles[1].media.last_block = (512ULL << 20) / handles[1].media.block_size - 1;
    handles[1].block_io.media = &handles[1].media;
    UINTN media_at = at;
    if (cd) at = add_node(path, at, 4, 2, 24);
    else { at = add_node(path, at, 4, 1, 42); store32(path + media_at + 4, 1); path[media_at + 40] = path[media_at + 41] = 2; }
    store64(path + media_at + 8, cd ? 32 : 2048); store64(path + media_at + 16, cd ? 1024 : 4096);
    prefix(&handles[2], path, at); handles[2].block = 1;
    handles[2].media.present = handles[2].media.partition = 1;
    handles[2].media.block_size = handles[1].media.block_size;
    handles[2].media.last_block = (cd ? 1024 : 4096) - 1;
    handles[2].block_io.media = &handles[2].media;
    loaded.DeviceHandle = &handles[2]; handle_count = 3;
}
static int guid_equal(const EFI_GUID *a, const EFI_GUID *b) { return memcmp(a, b, sizeof(*a)) == 0; }
static EFI_STATUS EFIAPI host_open_protocol(EFI_HANDLE raw, EFI_GUID *guid, void **out,
                                           EFI_HANDLE agent, EFI_HANDLE controller, UINT32 attributes)
{
    (void)agent; (void)controller; (void)attributes;
    struct HostHandle *h = raw;
    assert(h >= handles && h < handles + handle_count);
    if (guid_equal(guid, &boot_installer_device_path_guid)) *out = h->path;
    else if (guid_equal(guid, &boot_installer_block_io_guid) && h->block) *out = &h->block_io;
    else if (guid_equal(guid, &boot_installer_pci_io_guid) && h->pci) *out = &h->pci_io;
    else return EFI_UNSUPPORTED;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI host_locate(EFI_LOCATE_SEARCH_TYPE search, EFI_GUID *guid, void *key,
                                    UINTN *count, EFI_HANDLE **out)
{
    assert(search == ByProtocol && key == NULL);
    *count = 0; *out = malloc(handle_count * sizeof(EFI_HANDLE)); assert(*out);
    for (unsigned i = 0; i < handle_count; ++i)
        if ((guid_equal(guid, &boot_installer_pci_io_guid) && handles[i].pci) ||
            (guid_equal(guid, &boot_installer_block_io_guid) && handles[i].block)) (*out)[(*count)++] = &handles[i];
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI host_free_pool(void *buffer) { free(buffer); return EFI_SUCCESS; }

static struct EFI_FILE_PROTOCOL file;
static UINTN file_bytes = 4097;
static EFI_STATUS open_status, size_status, read_status, close_status, allocate_status;
static unsigned short_read_call, read_error_call;
static int zero_read, invalid_read, bad_allocation, high_allocation;
static unsigned fallback_mode, map_calls, pool_calls, pool_frees;
static int map_bad_stride, map_reserved, map_overflow, map_growing, map_pool_error;
static unsigned alloc_calls, free_calls, close_calls, read_calls;
static UINTN file_offset;
static void *allocation;
static UINTN allocation_bytes;
static EFI_STATUS EFIAPI host_allocate(enum EFI_ALLOCATE_TYPE type, enum EFI_MEMORY_TYPE memory,
                                      UINTN pages, EFI_PHYSICAL_ADDRESS *address)
{
    ++alloc_calls;
    assert(memory == EfiLoaderData);
    if (type == AllocateMaxAddress) assert(*address == BOOT_PACKAGE_ADDRESS_MAX);
    else assert(type == AllocateAnyPages || type == AllocateAddress);
    assert(pages == (file_bytes + 4095) / 4096);
    if (fallback_mode && (type == AllocateMaxAddress || (fallback_mode == 2 && type == AllocateAnyPages)))
        return EFI_OUT_OF_RESOURCES;
    if (EFI_ERROR(allocate_status)) return allocate_status;
    if (bad_allocation) { *address = BOOT_PACKAGE_ADDRESS_MAX + 1; return EFI_SUCCESS; }
    allocation_bytes = pages * 4096;
    void *hint = type == AllocateAddress ? (void *)*address : high_allocation ? (void *)0x140000000ULL : NULL;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | (hint ? MAP_FIXED_NOREPLACE : MAP_32BIT);
    allocation = mmap(hint, allocation_bytes, PROT_READ | PROT_WRITE, flags, -1, 0);
    assert(allocation != MAP_FAILED); *address = (UINT64)allocation; memset(allocation, 0xa5, allocation_bytes);
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI host_allocate_pool(enum EFI_MEMORY_TYPE memory, UINTN bytes, void **out)
{
    assert(memory == EfiLoaderData && bytes <= 1024U * 1024U + 4096);
    if (map_pool_error) return EFI_OUT_OF_RESOURCES;
    ++pool_calls; *out = malloc(bytes); assert(*out); return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI host_map_free(void *buffer)
{
    ++pool_frees; free(buffer); return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI host_memory_map(UINTN *bytes, EFI_MEMORY_DESCRIPTOR *map, UINTN *key,
                                       UINTN *stride, UINT32 *version)
{
    ++map_calls; *key = 1; *stride = map_bad_stride ? 39 : 40; *version = 1;
    if (!map || (map_growing && map_calls == 2))
    {
        *bytes = map ? *bytes + 40 : 80; return EFI_BUFFER_TOO_SMALL;
    }
    assert(*bytes >= 80); *bytes = 80;
    // A non-conventional entry precedes a valid 40-byte (unaligned) entry.
    UINT8 *raw = (UINT8 *)map; memset(raw, 0, 80);
    store32(raw, EfiReservedMemoryType); store64(raw + 8, 0x1000); store64(raw + 24, 4096);
    store32(raw + 40, map_reserved ? EfiReservedMemoryType : EfiConventionalMemory);
    store64(raw + 48, high_allocation ? 0x140000000ULL : 0x31000000ULL);
    store64(raw + 64, map_overflow ? ~(UINT64)0 : (file_bytes + 4095) / 4096);
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI host_free_pages(EFI_PHYSICAL_ADDRESS address, UINTN pages)
{
    ++free_calls;
    if (allocation) { assert(address == (UINT64)allocation && pages * 4096 == allocation_bytes); munmap(allocation, allocation_bytes); allocation = NULL; }
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI host_read(struct EFI_FILE_PROTOCOL *self, UINTN *bytes, void *buffer)
{
    assert(self == &file && *bytes <= BOOT_PACKAGE_READ_CHUNK);
    assert(*bytes == (file_bytes - file_offset < BOOT_PACKAGE_READ_CHUNK ?
                     file_bytes - file_offset : BOOT_PACKAGE_READ_CHUNK));
    assert((UINT64)buffer == (UINT64)allocation + file_offset);
    ++read_calls;
    if (EFI_ERROR(read_status) || read_calls == read_error_call) return EFI_DEVICE_ERROR;
    if (invalid_read) { ++*bytes; return EFI_SUCCESS; }
    if (zero_read) *bytes = 0;
    else if (read_calls == short_read_call) --*bytes;
    memset(buffer, 0x31, *bytes);
    file_offset += *bytes;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI host_close(struct EFI_FILE_PROTOCOL *self)
{
    assert(self == &file); ++close_calls; return close_status;
}
static EFI_STATUS open_boot_file(struct EFI_FILE_PROTOCOL *root, CHAR16 *path, struct EFI_FILE_PROTOCOL **out)
{
    assert(root == &file && path); *out = &file; return open_status;
}
static EFI_STATUS boot_file_size(struct EFI_FILE_PROTOCOL *self, UINTN *bytes)
{
    assert(self == &file); *bytes = file_bytes; return size_status;
}
int main(int argc, char **argv)
{
    assert(argc == 2); const char *which = argv[1];
    services.OpenProtocol = host_open_protocol; services.LocateHandleBuffer = host_locate;
    services.FreePool = host_free_pool; services.AllocatePages = host_allocate; services.FreePages = host_free_pages;
    file.Read = host_read; file.Close = host_close;
    if (!strncmp(which, "source_", 7))
    {
        setup_source(!strcmp(which, "source_cd2048"));
        if (!strcmp(which, "source_sata_zero"))
        { store16(handles[1].path + 24, 0); store16(handles[2].path + 24, 0); }
        if (!strcmp(which, "source_duplicate")) { handles[3] = handles[1]; handle_count = 4; }
        if (!strcmp(which, "source_wrong_pci")) pci_bad_location = 1;
        if (!strcmp(which, "source_wrong_class")) host_class = 0x010400;
        if (!strcmp(which, "source_overflow")) handles[1].media.last_block = ~(UINT64)0;
        if (!strcmp(which, "source_volume_mismatch")) ++handles[2].media.last_block;
        if (!strcmp(which, "source_usb")) handles[2].path[19] = 5;
        if (!strcmp(which, "source_relative")) loaded.DeviceHandle = NULL;
        XJ_INSTALLER_SOURCE source;
        boot_installer_capture_source(&source);
        if (!strcmp(which, "source_hd") || !strcmp(which, "source_cd2048") || !strcmp(which, "source_sata_zero"))
        {
            assert(xj_installer_source_valid(&source));
            if (!strcmp(which, "source_cd2048")) assert(source.physical_block_size == 2048 && source.flags == 1);
            assert(source.pci[0].bus == 3 && source.pci[0].device == 5);
        }
        else
        {
            assert(source.status != XJ_INSTALLER_SOURCE_SUPPORTED);
            assert(xj_installer_bytes_zero((const UINT8 *)&source + 4, sizeof(source) - 4));
            if (!strcmp(which, "source_duplicate")) assert(source.status == XJ_INSTALLER_SOURCE_AMBIGUOUS);
        }
        return 0;
    }
    if (!strcmp(which, "magic"))
    {
        assert(boot_installer_package_magic("XJPAK10\0", 8) == XJ_INSTALLER_FORMAT_PAK1);
        assert(boot_installer_package_magic("XJPAK20\0", 8) == XJ_INSTALLER_FORMAT_PAK2);
        assert(!boot_installer_package_magic("XJPAK20\0", 7));
        assert(!boot_installer_package_magic("XJPAK30\0", 8)); return 0;
    }
    if (!strcmp(which, "numbers"))
    {
        char text[32];
        boot_package_number(text, 0, 10); assert(!strcmp(text, "0"));
        boot_package_number(text, 4294967296ULL, 10); assert(!strcmp(text, "4294967296"));
        boot_package_number(text, ~(UINT64)0, 10); assert(!strcmp(text, "18446744073709551615"));
        boot_package_number(text, EFI_OUT_OF_RESOURCES, 16); assert(!strcmp(text, "0x8000000000000009"));
        return 0;
    }
    UINT64 already = 0;
    if (!strcmp(which, "missing")) open_status = EFI_NOT_FOUND;
    if (!strcmp(which, "open_error")) open_status = EFI_DEVICE_ERROR;
    if (!strcmp(which, "empty")) file_bytes = 0;
    if (!strcmp(which, "per_package_budget")) file_bytes = XJ_INSTALLER_PACKAGE_MAX + 1;
    if (!strcmp(which, "total_budget")) already = XJ_INSTALLER_PACKAGES_MAX;
    if (!strcmp(which, "total_overflow")) already = ~(UINT64)0;
    if (!strcmp(which, "size_error")) size_status = EFI_DEVICE_ERROR;
    if (!strcmp(which, "read_error")) read_status = EFI_DEVICE_ERROR;
    if (!strcmp(which, "short_read")) short_read_call = 1;
    if (!strcmp(which, "zero_read")) zero_read = 1;
    if (!strcmp(which, "invalid_read")) invalid_read = 1;
    if (!strcmp(which, "close_error")) close_status = EFI_DEVICE_ERROR;
    if (!strcmp(which, "allocate_error")) allocate_status = EFI_OUT_OF_RESOURCES;
    if (!strcmp(which, "allocate_high")) bad_allocation = 1;
    if (!strcmp(which, "above_4g")) high_allocation = 1;
    if (!strncmp(which, "fallback_", 9))
    {
        fallback_mode = !strcmp(which, "fallback_any") ? 1 : 2;
        services.GetMemoryMap = host_memory_map; services.AllocatePool = host_allocate_pool;
        services.FreePool = host_map_free;
        high_allocation = !strcmp(which, "fallback_above_4g");
        map_bad_stride = !strcmp(which, "fallback_bad_stride");
        map_reserved = !strcmp(which, "fallback_reserved");
        map_overflow = !strcmp(which, "fallback_overflow");
        map_growing = !strcmp(which, "fallback_growing");
        map_pool_error = !strcmp(which, "fallback_pool_error");
    }
    if (!strcmp(which, "chunked") || !strcmp(which, "chunked_short") || !strcmp(which, "late_read_error"))
        file_bytes = 2 * BOOT_PACKAGE_READ_CHUNK + 17;
    if (!strcmp(which, "chunked_short")) short_read_call = 2;
    if (!strcmp(which, "late_read_error")) read_error_call = 2;
    // Size-only admission checks deliberately fail allocation. They prove the
    // real loader reaches AllocatePages without reserving multiple GiB here.
    if (!strcmp(which, "large_package") || !strcmp(which, "limit_boundary"))
    {
        file_bytes = !strcmp(which, "large_package") ? 2385356109ULL : XJ_INSTALLER_PACKAGE_MAX;
        already = XJ_INSTALLER_PACKAGES_MAX - file_bytes;
        allocate_status = EFI_OUT_OF_RESOURCES;
    }
    XJ_INSTALLER_PACKAGE_SPAN span;
    BOOT_PACKAGE_DIAGNOSTIC diagnostic;
    void *buffer = (void *)1; UINTN bytes = 1;
    CHAR16 path[] = {'p', 0};
    EFI_STATUS result = read_boot_package(&file, path, &buffer, &bytes, &span, already, &diagnostic);
    if (!strcmp(which, "pages") || !strcmp(which, "chunked") || !strcmp(which, "above_4g") ||
        !strcmp(which, "fallback_any") || !strcmp(which, "fallback_address") ||
        !strcmp(which, "fallback_above_4g") || !strcmp(which, "fallback_growing"))
    {
        assert(result == EFI_SUCCESS && bytes == file_bytes && span.bytes == bytes &&
               span.pages == (file_bytes + 4095) / 4096);
        assert(span.physical == (UINT64)buffer && !(span.physical & 4095));
        assert(diagnostic.physical == span.physical && diagnostic.file_bytes == bytes && diagnostic.read_bytes == bytes);
        assert(!strcmp(diagnostic.code, "OK"));
        assert(read_calls == (file_bytes + BOOT_PACKAGE_READ_CHUNK - 1) / BOOT_PACKAGE_READ_CHUNK);
        for (UINTN i = 0; i < bytes; ++i) assert(((UINT8 *)buffer)[i] == 0x31);
        for (UINTN i = bytes; i < span.pages * 4096; ++i) assert(!((UINT8 *)buffer)[i]);
        assert(alloc_calls == (fallback_mode ? fallback_mode + 1 : 1) && free_calls == 0 && close_calls == 1);
        assert(pool_calls == pool_frees);
        if (high_allocation) assert(span.physical > 0xffffffffULL);
        host_free_pages(span.physical, span.pages);
    }
    else
    {
        assert(EFI_ERROR(result) && !buffer && !bytes && xj_installer_bytes_zero(&span, sizeof(span)));
        assert(close_calls == (EFI_ERROR(open_status) ? 0U : 1U));
        const char *code = "";
        if (!strcmp(which, "missing")) code = "PACKAGE_NOT_FOUND";
        if (!strcmp(which, "open_error")) code = "PACKAGE_OPEN_FAILED";
        if (!strcmp(which, "empty")) code = "PACKAGE_EMPTY";
        if (!strcmp(which, "per_package_budget")) code = "PACKAGE_TOO_LARGE";
        if (!strcmp(which, "total_budget") || !strcmp(which, "total_overflow")) code = "PACKAGES_TOO_LARGE";
        if (!strcmp(which, "size_error")) code = "PACKAGE_SIZE_FAILED";
        if (!strcmp(which, "read_error") || !strcmp(which, "late_read_error")) code = "PACKAGE_READ_FAILED";
        if (!strcmp(which, "short_read") || !strcmp(which, "chunked_short") || !strcmp(which, "zero_read"))
            code = "PACKAGE_TRUNCATED";
        if (!strcmp(which, "invalid_read")) code = "PACKAGE_INVALID_READ";
        if (!strcmp(which, "close_error")) code = "PACKAGE_CLOSE_FAILED";
        if (!strcmp(which, "allocate_error") || !strcmp(which, "large_package") || !strcmp(which, "limit_boundary"))
        {
            code = "PACKAGE_MEMORY_UNAVAILABLE";
            assert(result == EFI_OUT_OF_RESOURCES && alloc_calls == 2 && !free_calls);
            assert(diagnostic.file_bytes == file_bytes && !read_calls);
        }
        if (fallback_mode)
        {
            code = "PACKAGE_MEMORY_UNAVAILABLE";
            assert(result == EFI_OUT_OF_RESOURCES && alloc_calls == 2 && !free_calls && !read_calls);
            assert(pool_calls == pool_frees);
        }
        if (!strcmp(which, "allocate_high")) code = "PACKAGE_BAD_ALLOCATION";
        assert(!strcmp(diagnostic.code, code) && diagnostic.message && *diagnostic.message);
        if (!strcmp(which, "read_error") || !strcmp(which, "short_read") || !strcmp(which, "close_error") ||
            !strcmp(which, "allocate_high") || !strcmp(which, "chunked_short") || !strcmp(which, "zero_read") ||
            !strcmp(which, "invalid_read") || !strcmp(which, "late_read_error"))
            assert(alloc_calls == 1 && free_calls == 1);
        if (!strcmp(which, "empty") || !strcmp(which, "per_package_budget") || !strcmp(which, "total_budget") ||
            !strcmp(which, "total_overflow") || !strcmp(which, "size_error") || EFI_ERROR(open_status))
            assert(!alloc_calls && !free_calls);
    }
    assert(!allocation);
}
