// SPDX-License-Identifier: Apache-2.0
// Original Windows-only acceptance agent. Never linked into XJ380.
// Runs only in WinPE against this runner's single 128 MiB VM test disk.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <bcrypt.h>
#include <evntrace.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <winioctl.h>

static HANDLE             serial  = INVALID_HANDLE_VALUE;
static HANDLE             control = INVALID_HANDLE_VALUE;
static const wchar_t     *root;
static const char        *nonce;
static uint64_t           control_sequence;
static GUID               owned_guid;
static bool               owned_empty, trace_reserved;
static constexpr unsigned ControlRecord = 16384, ControlStart = 65536, ControlLimit = 4 * 1024 * 1024;
static constexpr unsigned ControlSlots = (ControlLimit - ControlStart) / ControlRecord;
static constexpr unsigned TraceStart   = 2 * 1024 * 1024;

static uint32_t crc32(const uint8_t *bytes, unsigned length)
{
    uint32_t value = ~0U;
    for (unsigned n = 0; n < length; ++n)
    {
        value ^= bytes[n];
        for (unsigned bit = 0; bit < 8; ++bit)
            value = (value >> 1) ^ (0xedb88320U & (0U - (value & 1)));
    }
    return ~value;
}

static void control_record(const char *text, unsigned length)
{
    if (control == INVALID_HANDLE_VALUE) return;
    if (length > ControlRecord - 64) ExitProcess(98);
    auto *record =
        static_cast<uint8_t *>(VirtualAlloc(nullptr, ControlRecord, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!record) ExitProcess(97);
    memcpy(record, "XJWINLOG", 8);
    uint64_t sequence = ++control_sequence;
    memcpy(record + 8, &sequence, 8);
    memcpy(record + 16, &length, 4);
    uint32_t checksum = crc32(reinterpret_cast<const uint8_t *>(text), length);
    memcpy(record + 20, &checksum, 4);
    memcpy(record + 24, nonce, 36);
    memcpy(record + 64, text, length);
    LARGE_INTEGER at;
    at.QuadPart = ControlStart + ((sequence - 1) % ControlSlots) * ControlRecord;
    if (trace_reserved && at.QuadPart >= TraceStart) ExitProcess(95);
    DWORD done;
    bool  success = SetFilePointerEx(control, at, nullptr, FILE_BEGIN) &&
                   WriteFile(control, record, ControlRecord, &done, nullptr) && done == ControlRecord;
    VirtualFree(record, 0, MEM_RELEASE);
    if (!success) ExitProcess(96);
}

static char     control_entries[8192];
static unsigned control_entries_used;

static void control_flush_entries()
{
    if (!control_entries_used) return;
    control_entries[control_entries_used++] = ']';
    control_entries[control_entries_used++] = '\n';
    control_record(control_entries, control_entries_used);
    control_entries_used = 0;
}

static void control_write(const char *text, unsigned length)
{
    // A large MFT-growth manifest must fit the reserved evidence region.
    // Batch only entry events; status/progress records retain their ordering.
    if (strncmp(text, "{\"event\":\"entry\",", 17) || length + 3 > sizeof(control_entries))
    {
        control_flush_entries();
        control_record(text, length);
        return;
    }
    if (control_entries_used + length + 3 > sizeof(control_entries)) control_flush_entries();
    char separator                          = control_entries_used ? ',' : '[';
    control_entries[control_entries_used++] = separator;
    memcpy(control_entries + control_entries_used, text, length);
    control_entries_used += length;
}

static void emit(const char *format, ...)
{
    char    text[8192];
    va_list arguments;
    va_start(arguments, format);
    int count = vsnprintf(text, sizeof(text) - 2, format, arguments);
    va_end(arguments);
    if (count < 0 || count > int(sizeof(text) - 2)) ExitProcess(98);
    text[count++] = '\n';
    text[count]   = 0;
    fputs(text, stdout);
    fflush(stdout);
    control_write(text, unsigned(count));
    if (serial != INVALID_HANDLE_VALUE)
    {
        DWORD done;
        WriteFile(serial, text, DWORD(count), &done, nullptr);
    }
}

static void fail(const char *stage)
{
    emit("{\"event\":\"fail\",\"stage\":\"%s\",\"error\":%lu}", stage, GetLastError());
    ExitProcess(2);
}

static void require(bool value, const char *stage)
{
    if (!value) fail(stage);
}

static void path(wchar_t *out, const wchar_t *name)
{
    require(swprintf_s(out, 1024, L"%s%s", root, name) > 0, "path");
}

static void target_disk()
{
    wchar_t windows[1024];
    require(GetWindowsDirectoryW(windows, 1024) && !_wcsnicmp(windows, L"X:\\Windows", 10), "WinPE-required");
    HANDLE disk = CreateFileW(L"\\\\.\\PhysicalDrive0", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    require(disk != INVALID_HANDLE_VALUE, "open-owned-disk");
    GET_LENGTH_INFORMATION length = {};
    DWORD                  done;
    require(DeviceIoControl(disk, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0, &length, sizeof(length), &done, nullptr) &&
                length.Length.QuadPart == 128LL * 1024 * 1024,
            "owned-disk-size");
    uint8_t data[32768] = {};
    require(DeviceIoControl(disk, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, nullptr, 0, data, sizeof(data), &done, nullptr),
            "owned-disk-layout");
    auto    *layout = reinterpret_cast<DRIVE_LAYOUT_INFORMATION_EX *>(data);
    unsigned fields[11];
    require(sscanf_s(nonce, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &fields[0], &fields[1], &fields[2], &fields[3],
                     &fields[4], &fields[5], &fields[6], &fields[7], &fields[8], &fields[9], &fields[10]) == 11,
            "owned-disk-guid-input");
    GUID expected = {fields[0], WORD(fields[1]), WORD(fields[2]), {}};
    for (unsigned n = 0; n < 8; ++n)
        expected.Data4[n] = BYTE(fields[n + 3]);
    require(layout->PartitionStyle == PARTITION_STYLE_GPT && !memcmp(&layout->Gpt.DiskId, &expected, sizeof(expected)),
            "owned-disk-guid");
    owned_guid  = expected;
    owned_empty = true;
    require(layout->Gpt.StartingUsableOffset.QuadPart >= ControlLimit, "owned-control-reservation");
    for (unsigned n = 0; n < layout->PartitionCount; ++n)
        if (layout->PartitionEntry[n].PartitionLength.QuadPart)
        {
            owned_empty = false;
            require(layout->PartitionEntry[n].StartingOffset.QuadPart >= ControlLimit, "owned-control-exclusion");
        }
    CloseHandle(disk);
    // Test evidence occupies a GPT-reserved region outside every partition.
    // It is not an NTFS recovery log and is never used by the XJ380 driver.
    control = CreateFileW(L"\\\\.\\PhysicalDrive0", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          nullptr, OPEN_EXISTING, FILE_FLAG_WRITE_THROUGH, nullptr);
    require(control != INVALID_HANDLE_VALUE, "owned-control-open");
    auto *record =
        static_cast<uint8_t *>(VirtualAlloc(nullptr, ControlRecord, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    require(record != nullptr, "owned-control-buffer");
    for (unsigned slot = 0; slot < ControlSlots; ++slot)
    {
        LARGE_INTEGER at;
        at.QuadPart = ControlStart + uint64_t(slot) * ControlRecord;
        require(SetFilePointerEx(control, at, nullptr, FILE_BEGIN) &&
                    ReadFile(control, record, ControlRecord, &done, nullptr) && done == ControlRecord,
                "owned-control-read");
        uint64_t sequence;
        unsigned payload_length;
        uint32_t checksum;
        memcpy(&sequence, record + 8, 8);
        memcpy(&payload_length, record + 16, 4);
        memcpy(&checksum, record + 20, 4);
        if (!memcmp(record, "XJWINLOG", 8) && !memcmp(record + 24, nonce, 36) && payload_length <= ControlRecord - 64 &&
            crc32(record + 64, payload_length) == checksum && sequence > control_sequence)
            control_sequence = sequence;
    }
    VirtualFree(record, 0, MEM_RELEASE);
    LARGE_INTEGER trace_at;
    trace_at.QuadPart = TraceStart;
    uint8_t trace_header[512];
    require(SetFilePointerEx(control, trace_at, nullptr, FILE_BEGIN) &&
                ReadFile(control, trace_header, sizeof(trace_header), &done, nullptr) && done == sizeof(trace_header),
            "owned-trace-header");
    trace_reserved = !memcmp(trace_header, "XJNTRACE", 8) && !memcmp(trace_header + 16, nonce, 36);
    emit("{\"event\":\"agent-start\"}");
}

static void report_ntfs_symbols()
{
    // Report only public PE/CodeView metadata for resolving diagnostic stacks.
    // No Windows executable code or implementation is imported into XJ380.
    HANDLE input = CreateFileW(L"X:\\Windows\\System32\\drivers\\ntfs.sys", GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, 0, nullptr);
    LARGE_INTEGER size = {};
    require(input != INVALID_HANDLE_VALUE && GetFileSizeEx(input, &size) && size.QuadPart > 1024 &&
                size.QuadPart <= 16 * 1024 * 1024,
            "ntfs-symbol-image-size");
    auto *data =
        static_cast<uint8_t *>(VirtualAlloc(nullptr, SIZE_T(size.QuadPart), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    DWORD done;
    require(data && ReadFile(input, data, DWORD(size.QuadPart), &done, nullptr) && done == size.QuadPart,
            "ntfs-symbol-image-read");
    CloseHandle(input);
    auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(data);
    require(dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 &&
                uint64_t(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) <= uint64_t(size.QuadPart),
            "ntfs-symbol-pe-offset");
    auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(data + dos->e_lfanew);
    require(nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
                nt->FileHeader.NumberOfSections <= 64,
            "ntfs-symbol-pe-header");
    const IMAGE_SECTION_HEADER *sections = IMAGE_FIRST_SECTION(nt);
    require(reinterpret_cast<const uint8_t *>(sections + nt->FileHeader.NumberOfSections) <= data + size.QuadPart,
            "ntfs-symbol-section-bounds");
    auto debug = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    for (unsigned n = 0; n < nt->FileHeader.NumberOfSections; ++n)
    {
        auto &section = sections[n];
        emit("{\"event\":\"ntfs-pe-section\",\"index\":%u,\"rva\":%lu,\"bytes\":%lu}", n + 1, section.VirtualAddress,
             section.Misc.VirtualSize);
        if (debug.VirtualAddress < section.VirtualAddress ||
            debug.VirtualAddress - section.VirtualAddress >= section.SizeOfRawData)
            continue;
        uint64_t at = uint64_t(section.PointerToRawData) + debug.VirtualAddress - section.VirtualAddress;
        require(debug.Size <= 4096 && at + debug.Size <= uint64_t(size.QuadPart), "ntfs-symbol-debug-bounds");
        for (unsigned k = 0; k + sizeof(IMAGE_DEBUG_DIRECTORY) <= debug.Size; k += sizeof(IMAGE_DEBUG_DIRECTORY))
        {
            auto *entry = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY *>(data + at + k);
            if (entry->Type != IMAGE_DEBUG_TYPE_CODEVIEW) continue;
            require(entry->SizeOfData >= 24 &&
                        uint64_t(entry->PointerToRawData) + entry->SizeOfData <= uint64_t(size.QuadPart),
                    "ntfs-symbol-codeview-bounds");
            const uint8_t *cv = data + entry->PointerToRawData;
            if (memcmp(cv, "RSDS", 4)) continue;
            GUID  guid;
            DWORD age;
            memcpy(&guid, cv + 4, sizeof(guid));
            memcpy(&age, cv + 20, sizeof(age));
            emit("{\"event\":\"ntfs-pdb\",\"guid\":\"%08lX%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X\","
                 "\"age\":%lu,\"timestamp\":%lu,\"image_bytes\":%lld}",
                 guid.Data1, guid.Data2, guid.Data3, guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3],
                 guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7], age, nt->FileHeader.TimeDateStamp,
                 size.QuadPart);
        }
    }
    VirtualFree(data, 0, MEM_RELEASE);
}

static void trace_fixture(const wchar_t *source_path)
{
    // Start from an empty, nonce-authenticated GPT disk so NTFS recovery cannot
    // run before ETW is enabled. Only this disposable WinPE disk is written.
    require(owned_empty, "trace-empty-disk-required");
    report_ntfs_symbols();
    wchar_t drive[] = {source_path[0], L':', L'\\', 0};
    require(source_path[1] == L':' && GetDriveTypeW(drive) == DRIVE_CDROM, "trace-readonly-fixture-media");
    HANDLE source = CreateFileW(source_path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    require(source != INVALID_HANDLE_VALUE, "trace-fixture-open");
    LARGE_INTEGER size;
    require(GetFileSizeEx(source, &size) && size.QuadPart == 128LL * 1024 * 1024, "trace-fixture-size");
    auto *buffer = static_cast<uint8_t *>(VirtualAlloc(nullptr, 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    require(buffer != nullptr, "trace-copy-buffer");
    DWORD done;
    require(ReadFile(source, buffer, 65536, &done, nullptr) && done == 65536 && !memcmp(buffer + 512, "EFI PART", 8) &&
                !memcmp(buffer + 512 + 56, &owned_guid, sizeof(owned_guid)),
            "trace-fixture-guid");
    struct TraceProperties
    {
        EVENT_TRACE_PROPERTIES properties;
        wchar_t                session[64], filename[128];
    } trace = {};
    wcscpy_s(trace.session, L"XJ380-Disposable-Ntfs-Recovery");
    wcscpy_s(trace.filename, L"X:\\xj380-ntfs.etl");
    trace.properties.Wnode.BufferSize    = sizeof(trace);
    trace.properties.Wnode.Flags         = WNODE_FLAG_TRACED_GUID;
    trace.properties.Wnode.ClientContext = 1;
    trace.properties.BufferSize          = 64;
    trace.properties.MinimumBuffers      = 2;
    trace.properties.MaximumBuffers      = 4;
    trace.properties.MaximumFileSize     = 1;
    trace.properties.LogFileMode         = EVENT_TRACE_FILE_MODE_SEQUENTIAL;
    trace.properties.LoggerNameOffset    = offsetof(TraceProperties, session);
    trace.properties.LogFileNameOffset   = offsetof(TraceProperties, filename);
    TRACEHANDLE session                  = 0;
    ULONG       status                   = StartTraceW(&session, trace.session, &trace.properties);
    SetLastError(status);
    require(status == ERROR_SUCCESS, "trace-start");
    const GUID provider = {
        0x3ff37a1c, 0xa68d, 0x4d6e, {0x8c, 0x9b, 0xf7, 0x9e, 0x8b, 0x16, 0xc4, 0x82}
    };
    status = EnableTraceEx2(session, &provider, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_VERBOSE, ~0ULL, 0, 5000,
                            nullptr);
    emit("{\"event\":\"trace-enabled\",\"status\":%lu}", status);
    const GUID extra_providers[] = {
        {0xdd70bc80, 0xef44, 0x421b, {0x8a, 0xc3, 0xcd, 0x31, 0xda, 0x61, 0x3a, 0x4e}},
        {0x038d388d, 0x067d, 0x3436, {0x05, 0x67, 0x05, 0x9c, 0x7e, 0x4f, 0xbc, 0x3f}}
    };
    for (unsigned n = 0; n < sizeof(extra_providers) / sizeof(extra_providers[0]); ++n)
    {
        ULONG enabled = EnableTraceEx2(session, extra_providers + n, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                       TRACE_LEVEL_VERBOSE, ~0ULL, 0, 5000, nullptr);
        emit("{\"event\":\"trace-extra-provider\",\"index\":%u,\"status\":%lu}", n, enabled);
    }
    if (status == ERROR_SUCCESS)
    {
        // Publish data and backup GPT first, then the primary GPT. Preserve the
        // entire reserved control region and ask the disk driver to rescan.
        for (unsigned pass = 0; pass < 2; ++pass)
        {
            uint64_t begin = pass ? 0 : ControlLimit, limit = pass ? ControlStart : uint64_t(size.QuadPart);
            for (uint64_t position = begin; position < limit;)
            {
                DWORD         count = DWORD(limit - position > 1024 * 1024 ? 1024 * 1024 : limit - position);
                LARGE_INTEGER at;
                at.QuadPart = position;
                require(SetFilePointerEx(source, at, nullptr, FILE_BEGIN) &&
                            ReadFile(source, buffer, count, &done, nullptr) && done == count,
                        "trace-fixture-read");
                require(SetFilePointerEx(control, at, nullptr, FILE_BEGIN) &&
                            WriteFile(control, buffer, count, &done, nullptr) && done == count,
                        "trace-fixture-write");
                position += count;
            }
        }
        require(FlushFileBuffers(control) != FALSE, "trace-fixture-flush");
        require(DeviceIoControl(control, IOCTL_DISK_UPDATE_PROPERTIES, nullptr, 0, nullptr, 0, &done, nullptr) != FALSE,
                "trace-fixture-rescan");
        Sleep(3000);
        wchar_t  name[1024], label[64];
        HANDLE   search = FindFirstVolumeW(name, 1024);
        unsigned probes = 0;
        if (search != INVALID_HANDLE_VALUE)
        {
            do
            {
                // Querying the volume forces its filesystem mount while the
                // trace is active. A rejected NTFS volume is diagnostic data.
                BOOL mounted = GetVolumeInformationW(name, label, 64, nullptr, nullptr, nullptr, nullptr, 0);
                emit("{\"event\":\"trace-mount-probe\",\"mounted\":%u,\"error\":%lu}", unsigned(mounted),
                     mounted ? 0UL : GetLastError());
                ++probes;
            } while (FindNextVolumeW(search, name, 1024));
            FindVolumeClose(search);
        }
        emit("{\"event\":\"trace-mount-probes\",\"count\":%u}", probes);
    }
    ULONG stopped = ControlTraceW(session, trace.session, &trace.properties, EVENT_TRACE_CONTROL_STOP);
    emit("{\"event\":\"trace-stopped\",\"status\":%lu,\"lost\":%lu}", stopped, trace.properties.EventsLost);
    CloseHandle(source);
    VirtualFree(buffer, 0, MEM_RELEASE);
    SetLastError(status);
    require(status == ERROR_SUCCESS && stopped == ERROR_SUCCESS, "trace-session-complete");

    HANDLE input = CreateFileW(trace.filename, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    require(input != INVALID_HANDLE_VALUE && GetFileSizeEx(input, &size) && size.QuadPart > 0 &&
                size.QuadPart <= ControlLimit - TraceStart - 512,
            "trace-export-size");
    unsigned length = unsigned(size.QuadPart), total = (length + 512 + 511) & ~511U;
    buffer = static_cast<uint8_t *>(VirtualAlloc(nullptr, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    require(buffer != nullptr && ReadFile(input, buffer + 512, length, &done, nullptr) && done == length,
            "trace-export-read");
    CloseHandle(input);
    memcpy(buffer, "XJNTRACE", 8);
    memcpy(buffer + 8, &length, 4);
    uint32_t checksum = crc32(buffer + 512, length);
    memcpy(buffer + 12, &checksum, 4);
    memcpy(buffer + 16, nonce, 36);
    LARGE_INTEGER at;
    at.QuadPart = TraceStart;
    require(SetFilePointerEx(control, at, nullptr, FILE_BEGIN) && WriteFile(control, buffer, total, &done, nullptr) &&
                done == total,
            "trace-export-write");
    trace_reserved = true;
    VirtualFree(buffer, 0, MEM_RELEASE);
    emit("{\"event\":\"trace-export\",\"bytes\":%u,\"crc32\":%u}", length, checksum);
}

static void volume()
{
    require(!_wcsicmp(root, L"R:\\"), "owned-drive-letter");
    HANDLE v = CreateFileW(L"\\\\.\\R:", 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    require(v != INVALID_HANDLE_VALUE, "owned-volume");
    VOLUME_DISK_EXTENTS extents = {};
    DWORD               done;
    require(DeviceIoControl(v, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, &extents, sizeof(extents), &done,
                            nullptr) &&
                extents.NumberOfDiskExtents == 1 && extents.Extents[0].DiskNumber == 0,
            "owned-volume-extent");
    CloseHandle(v);
    wchar_t label[64], filesystem[64];
    require(GetVolumeInformationW(root, label, 64, nullptr, nullptr, nullptr, filesystem, 64) &&
                !_wcsicmp(label, L"XJNTFSP3") && !_wcsicmp(filesystem, L"NTFS"),
            "owned-volume-label");
    DWORD sectors, bytes, available, clusters;
    require(GetDiskFreeSpaceW(root, &sectors, &bytes, &available, &clusters) && sectors * bytes == 4096,
            "owned-volume-cluster");
    emit("{\"event\":\"geometry\",\"sector\":%lu,\"cluster\":%lu}", bytes, sectors * bytes);
}

static void assign_volume()
{
    wchar_t name[1024], selected[1024] = {};
    HANDLE  search = FindFirstVolumeW(name, 1024);
    require(search != INVALID_HANDLE_VALUE, "find-owned-volume");
    do
    {
        wchar_t label[64], filesystem[64];
        if (!GetVolumeInformationW(name, label, 64, nullptr, nullptr, nullptr, filesystem, 64) ||
            _wcsicmp(label, L"XJNTFSP3") || _wcsicmp(filesystem, L"NTFS"))
            continue;
        require(!selected[0], "unique-owned-volume");
        wcscpy_s(selected, name);
    } while (FindNextVolumeW(search, name, 1024));
    FindVolumeClose(search);
    require(selected[0] != 0, "owned-volume-present");
    wchar_t current[1024];
    if (GetVolumeNameForVolumeMountPointW(L"R:\\", current, 1024))
        require(!_wcsicmp(current, selected), "owned-drive-unused");
    else
    {
        // WinPE's mount manager can reject a new persistent drive-letter
        // mapping. Define an alias to the already authenticated volume instead.
        unsigned length = unsigned(wcslen(selected));
        require(length > 5 && selected[length - 1] == L'\\', "owned-volume-name");
        selected[length - 1] = 0;
        wchar_t target[1024];
        require(QueryDosDeviceW(selected + 4, target, 1024) != 0, "owned-volume-device");
        if (QueryDosDeviceW(L"R:", current, 1024))
            require(!_wcsicmp(current, target), "owned-drive-unused");
        else
            require(DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM, L"R:", target) != FALSE,
                    "assign-owned-volume");
    }
}

static void write_file(const wchar_t *name, const void *data, DWORD length, bool durable = true)
{
    wchar_t full[1024];
    path(full, name);
    HANDLE file = CreateFileW(full, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    require(file != INVALID_HANDLE_VALUE, "create-file");
    DWORD done;
    require(WriteFile(file, data, length, &done, nullptr) && done == length, "write-file");
    if (durable) require(FlushFileBuffers(file) != FALSE, "flush-file");
    require(CloseHandle(file) != FALSE, "close-file");
}

static void check_file(const wchar_t *name, const void *data, DWORD length)
{
    wchar_t full[1024];
    path(full, name);
    HANDLE file = CreateFileW(full, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    require(file != INVALID_HANDLE_VALUE, "read-open");
    LARGE_INTEGER size;
    require(GetFileSizeEx(file, &size) && size.QuadPart == length, "read-size");
    uint8_t     actual[4096];
    const auto *expected = static_cast<const uint8_t *>(data);
    for (DWORD offset = 0; offset < length;)
    {
        DWORD amount = length - offset, done;
        if (amount > sizeof(actual)) amount = sizeof(actual);
        require(ReadFile(file, actual, amount, &done, nullptr) && done == amount &&
                    !memcmp(actual, expected + offset, amount),
                "read-bytes");
        offset += amount;
    }
    CloseHandle(file);
}

static void marker(bool create)
{
    if (create)
        write_file(L".xj380-ntfs-test", nonce, DWORD(strlen(nonce)));
    else
        check_file(L".xj380-ntfs-test", nonce, DWORD(strlen(nonce)));
}

static void seed()
{
    marker(true);
    const char resident[] = "NTFS resident fixture\n";
    const char unicode[]  = "\xe5\x8f\xaa\xe8\xaf\xbb NTFS\n";
    uint8_t    data[12000], other[12000];
    for (unsigned n = 0; n < sizeof(data); ++n)
    {
        data[n]  = uint8_t((n * 79 + 17) % 256);
        other[n] = uint8_t(n % 251);
    }
    write_file(L"resident.txt", resident, sizeof(resident) - 1);
    write_file(L"nonresident.bin", data, sizeof(data));
    write_file(L"data.bin", other, sizeof(other));
    write_file(L"\x4e2d\x6587-\xd83c\xdf1f.txt", unicode, sizeof(unicode) - 1);
    emit("{\"event\":\"seed-pass\"}");
}

static void verify_native()
{
    uint8_t data[20000] = {};
    for (unsigned n = 0; n < 17; ++n)
        data[n] = uint8_t(n % 251);
    check_file(L"Renamed-\x4e2d\x6587.bin", data, sizeof(data));
    check_file(L"RENAMED-\x4e2d\x6587.BIN", data, sizeof(data));
    check_file(L"new.txt", nullptr, 0);
    emit("{\"event\":\"native-core-pass\"}");
}

static void verify_vfs(unsigned growth_files)
{
    uint8_t data[9000] = {};
    for (unsigned n = 0; n < 17; ++n)
        data[n] = uint8_t((n * 79 + 17) % 256);
    check_file(L"Renamed-\x4e2d\x6587.bin", data, sizeof(data));
    check_file(L"RENAMED-\x4e2d\x6587.BIN", data, sizeof(data));
    memset(data, 0xb6, 30);
    check_file(L"resident.txt", data, 30);
    for (unsigned n = 0; n < growth_files; ++n)
    {
        wchar_t name[128];
        swprintf_s(name, L"growth-%u\\entry-%03u", n / 40, n);
        check_file(name, nullptr, 0);
    }
    emit("{\"event\":\"native-vfs-pass\"}");
}

static void windows_return()
{
    uint8_t data[4097];
    for (unsigned n = 0; n < sizeof(data); ++n)
        data[n] = uint8_t((n * 13 + 7) % 256);
    write_file(L"windows-return.bin", data, sizeof(data));
    emit("{\"event\":\"windows-return-pass\"}");
}

static void json_string(const wchar_t *text, char *out, unsigned capacity)
{
    unsigned at = 0;
    for (; *text; ++text)
    {
        require(at + 7 < capacity, "json-name");
        unsigned c = *text;
        if (c == L'\\')
            out[at++] = '/';
        else if (c == L'"')
        {
            out[at++] = '\\';
            out[at++] = '"';
        }
        else if (c < 32 || c > 126)
            at += sprintf_s(out + at, capacity - at, "\\u%04x", c);
        else
            out[at++] = char(c);
    }
    out[at] = 0;
}

static void sha256(const wchar_t *name, uint8_t *digest, uint64_t &size)
{
    wchar_t full[1024];
    path(full, name);
    HANDLE file = CreateFileW(full, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    require(file != INVALID_HANDLE_VALUE, "manifest-open");
    BCRYPT_ALG_HANDLE  algorithm;
    BCRYPT_HASH_HANDLE hash;
    require(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0, "hash-algorithm");
    require(BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) == 0, "hash-create");
    uint8_t data[65536];
    DWORD   done;
    size = 0;
    do
    {
        require(ReadFile(file, data, sizeof(data), &done, nullptr) != FALSE, "manifest-read");
        require(BCryptHashData(hash, data, done, 0) == 0, "hash-data");
        size += done;
    } while (done);
    require(BCryptFinishHash(hash, digest, 32, 0) == 0, "hash-finish");
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    CloseHandle(file);
}

static void manifest(const wchar_t *relative, unsigned depth = 0)
{
    require(depth < 8, "manifest-depth");
    wchar_t pattern[1024];
    path(pattern, relative);
    wcscat_s(pattern, L"*");
    WIN32_FIND_DATAW item;
    HANDLE           search = FindFirstFileW(pattern, &item);
    require(search != INVALID_HANDLE_VALUE, "manifest-enumeration");
    do
    {
        if (!wcscmp(item.cFileName, L".") || !wcscmp(item.cFileName, L"..")) continue;
        if (!*relative && (item.cFileName[0] == L'$' || !_wcsicmp(item.cFileName, L"System Volume Information")))
            continue;
        require(!(item.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT), "manifest-reparse");
        wchar_t name[1024];
        swprintf_s(name, L"%s%s", relative, item.cFileName);
        char encoded[6144];
        json_string(name, encoded, sizeof(encoded));
        if (item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            emit("{\"event\":\"entry\",\"path\":\"%s\",\"directory\":true}", encoded);
            wcscat_s(name, L"\\");
            manifest(name, depth + 1);
        }
        else
        {
            uint8_t  digest[32];
            uint64_t size;
            sha256(name, digest, size);
            char hex[65];
            for (unsigned n = 0; n < 32; ++n)
                sprintf_s(hex + n * 2, 3, "%02x", digest[n]);
            emit("{\"event\":\"entry\",\"path\":\"%s\",\"directory\":false,\"size\":%llu,\"sha256\":\"%s\"}", encoded,
                 (unsigned long long)size, hex);
        }
    } while (FindNextFileW(search, &item));
    require(GetLastError() == ERROR_NO_MORE_FILES, "manifest-complete");
    FindClose(search);
}

static void stress()
{
    wchar_t directory[1024];
    path(directory, L"stress");
    require(CreateDirectoryW(directory, nullptr) || GetLastError() == ERROR_ALREADY_EXISTS, "stress-directory");
    emit("{\"event\":\"stress-start\"}");
    for (unsigned n = 0;; ++n)
    {
        wchar_t temporary[1024], final[1024], name[128];
        swprintf_s(name, L"stress\\entry-%02u.tmp", n % 24);
        path(temporary, name);
        swprintf_s(name, L"stress\\entry-%02u.bin", n % 24);
        path(final, name);
        DeleteFileW(final);
        HANDLE file = CreateFileW(temporary, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
        require(file != INVALID_HANDLE_VALUE, "stress-create");
        CloseHandle(file);
        require(MoveFileExW(temporary, final, MOVEFILE_REPLACE_EXISTING) != FALSE, "stress-rename");
        if (!(n % 16)) emit("{\"event\":\"stress-progress\",\"iteration\":%u}", n);
        Sleep(1);
    }
}

int wmain(int argc, wchar_t **argv)
{
    serial = CreateFileW(L"\\\\.\\COM1", GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (serial != INVALID_HANDLE_VALUE)
    {
        DCB configuration       = {};
        configuration.DCBlength = sizeof(configuration);
        if (GetCommState(serial, &configuration))
        {
            configuration.BaudRate = 115200;
            configuration.ByteSize = 8;
            configuration.StopBits = ONESTOPBIT;
            configuration.Parity   = NOPARITY;
            SetCommState(serial, &configuration);
        }
    }
    emit("{\"event\":\"agent-start\"}");
    require(argc >= 4, "arguments");
    root = argv[2];
    char token[64];
    require(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[3], -1, token, sizeof(token), nullptr, nullptr) > 0,
            "nonce");
    nonce = token;
    require(strlen(nonce) == 36, "nonce-length");
    target_disk();
    if (!wcscmp(argv[1], L"trace-install"))
    {
        require(argc == 5, "trace-fixture-arguments");
        trace_fixture(argv[4]);
        return 0;
    }
    if (!wcscmp(argv[1], L"log"))
    {
        require(argc == 5 && !_wcsnicmp(argv[4], L"X:\\", 3), "owned-ram-log");
        HANDLE input = CreateFileW(argv[4], GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        require(input != INVALID_HANDLE_VALUE, "owned-ram-log-open");
        uint8_t bytes[192];
        DWORD   count;
        do
        {
            require(ReadFile(input, bytes, sizeof(bytes), &count, nullptr) != FALSE, "owned-ram-log-read");
            char hex[385];
            for (DWORD n = 0; n < count; ++n)
                sprintf_s(hex + n * 2, 3, "%02x", bytes[n]);
            hex[count * 2] = 0;
            if (count) emit("{\"event\":\"command-output\",\"codepage\":%u,\"hex\":\"%s\"}", GetOEMCP(), hex);
        } while (count);
        CloseHandle(input);
        return 0;
    }
    if (!wcscmp(argv[1], L"chkdsk"))
    {
        require(argc == 5, "chkdsk-code");
        emit("{\"event\":\"chkdsk\",\"code\":%u}", unsigned(_wtoi(argv[4])));
        return 0;
    }
    if (!wcscmp(argv[1], L"done"))
    {
        emit("{\"event\":\"shutdown-request\"}");
        return 0;
    }
    if (!wcscmp(argv[1], L"failed"))
    {
        emit("{\"event\":\"script-fail\"}");
        return 2;
    }
    if (!wcscmp(argv[1], L"authorize"))
    {
        emit("{\"event\":\"authorize-pass\"}");
        return 0;
    }
    if (!wcscmp(argv[1], L"assign"))
    {
        assign_volume();
        volume();
        marker(false);
        emit("{\"event\":\"assign-pass\"}");
        return 0;
    }
    volume();
    if (!wcscmp(argv[1], L"seed"))
        seed();
    else
    {
        marker(false);
        if (!wcscmp(argv[1], L"native-core"))
        {
            verify_native();
            windows_return();
        }
        else if (!wcscmp(argv[1], L"native-vfs"))
        {
            require(argc == 5, "growth-count");
            int count = _wtoi(argv[4]);
            require(count >= 0 && count <= 1000, "growth-count-range");
            verify_vfs(unsigned(count));
            windows_return();
        }
        else if (!wcscmp(argv[1], L"stress"))
            stress();
        else
            require(!wcscmp(argv[1], L"manifest"), "command");
    }
    manifest(L"");
    emit("{\"event\":\"agent-pass\"}");
    return 0;
}
