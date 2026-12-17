#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../kmod/gpu/nvidia/boot.h"
#include "../kmod/gpu/nvidia/gsp_queue.h"

using namespace gpu::nvidia;

namespace {
using Bytes = std::vector<uint8_t>;

template <class T>
void put(uint8_t *bytes, size_t offset, T value)
{
    memcpy(bytes + offset, &value, sizeof(value));
}

template <class T>
T get(const uint8_t *bytes, size_t offset)
{
    T value;
    memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

struct Section
{
    uint64_t offset, bytes;
    const char *name;
};

struct File
{
    uint64_t bytes;
    Bytes header;
    uint8_t fill;
    uint64_t fail_at = UINT64_MAX;
    size_t max_read = 65536;

    static size_t read(void *context, uint64_t offset, void *dst, size_t bytes)
    {
        const auto &file = *static_cast<File *>(context);
        assert(offset <= file.bytes && bytes <= file.bytes - offset);
        if (offset >= file.fail_at) return 0;
        bytes = std::min({bytes, file.max_read, size_t(file.fail_at - offset)});
        memset(dst, file.fill, bytes);
        if (offset < file.header.size())
            memcpy(dst, file.header.data() + offset, std::min(bytes, file.header.size() - size_t(offset)));
        return bytes;
    }

    FirmwareFile view() { return {this, bytes, read}; }
};

File elf(bool wide, uint64_t size, uint8_t fill, std::initializer_list<Section> sections)
{
    // Place the section headers and names in a small synthetic metadata region.
    // The reader supplies a deterministic byte pattern for the actual payload.
    File file{size, Bytes(4096), fill};
    const unsigned header = wide ? 64 : 52;
    const unsigned stride = wide ? 64 : 40;
    const unsigned names = header + (sections.size() + 2) * stride;
    uint8_t *raw = file.header.data();
    memcpy(raw, "\x7f" "ELF", 4);
    raw[4] = wide ? 2 : 1;
    raw[5] = raw[6] = 1;
    put<uint16_t>(raw, 18, wide ? 243 : 0);
    put<uint32_t>(raw, 20, 1);
    put<uint32_t>(raw, wide ? 40 : 32, header);
    put<uint16_t>(raw, header - 12, header);
    put<uint16_t>(raw, header - 6, stride);
    put<uint16_t>(raw, header - 4, sections.size() + 2);
    put<uint16_t>(raw, header - 2, 1);
    auto set_section = [&](unsigned index, uint32_t name, uint32_t type, uint64_t offset, uint64_t bytes) {
        auto *entry = raw + header + index * stride;
        put(entry, 0, name);
        put(entry, 4, type);
        if (wide)
        {
            put(entry, 24, offset);
            put(entry, 32, bytes);
        }
        else
        {
            put<uint32_t>(entry, 16, offset);
            put<uint32_t>(entry, 20, bytes);
        }
    };
    unsigned index = 2;
    uint32_t name_offset = 1;
    for (const auto &section : sections)
    {
        set_section(index++, name_offset, 1, section.offset, section.bytes);
        const size_t name_bytes = strlen(section.name) + 1;
        memcpy(raw + names + name_offset, section.name, name_bytes);
        name_offset += name_bytes;
    }
    set_section(1, 0, 3, names, name_offset);
    return file;
}

File bootloader()
{
    File file{kBootloaderFileBytes, Bytes(108), 0xb8};
    auto *raw = file.header.data();
    put<uint32_t>(raw, 0, 0x10de);
    put<uint32_t>(raw, 4, 1);
    put<uint32_t>(raw, 12, 24);
    put<uint32_t>(raw, 16, 108);
    put<uint32_t>(raw, 20, kBootloaderBytes);
    put<uint32_t>(raw, 24, 5);
    put<uint32_t>(raw, 24 + 32, 0);
    put<uint32_t>(raw, 24 + 36, 0xa00);
    put<uint32_t>(raw, 24 + 40, 0xa00);
    put<uint32_t>(raw, 24 + 44, 0xa800);
    put<uint32_t>(raw, 24 + 48, 0xb200);
    put<uint32_t>(raw, 24 + 52, 0x25800);
    return file;
}

constexpr uint32_t kBlackwellAppVersion = 0x010204ab;

struct Files
{
    File gsp = elf(true, kGspFileBytes, 0xa7, {{4096, kGspImageBytes, ".fwimage"},
                                              {4096 + kGspImageBytes, kGspSignatureBytes, ".fwsignature_gb20x"}});
    File boot = bootloader();
    File fmc = elf(false, kFmcFileBytes, 0xc9, {{580, kFmcImageBytes, "image"},
                                              {336, 48, "hash"}, {384, 96, "signature"}, {480, 97, "publickey"}});

    Files()
    {
        put<uint32_t>(boot.header.data(), 24 + 28, kBlackwellAppVersion);
        fmc.header.resize(580);
        memset(fmc.header.data() + 336, 0xd1, 48);
        memset(fmc.header.data() + 384, 0xd2, 96);
        memset(fmc.header.data() + 480, 0xd3, 97);
    }

    FirmwareFiles view() { return {gsp.view(), boot.view(), fmc.view()}; }
};

struct FalconFiles
{
    File gsp;
    File boot = bootloader();
    File booter;

    explicit FalconFiles(GspArchitecture architecture = GspArchitecture::Ada)
        : gsp(elf(true, kGspFileBytes, 0xa7, {{4096, kGspImageBytes, ".fwimage"},
                    {4096 + kGspImageBytes, kGspSignatureBytes, architecture == GspArchitecture::Ampere
                                                                ? ".fwsignature_ga10x" : ".fwsignature_ad10x"},
                    {1024, 8, ".fwversion"}})),
          booter{architecture == GspArchitecture::Ampere ? kAmpereBooterFileBytes : kAdaBooterFileBytes,
                 Bytes(888), 0xa1}
    {
        const bool ampere = architecture == GspArchitecture::Ampere;
        memcpy(gsp.header.data() + 1024, "570.190", 8);
        boot.bytes = ampere ? kAmpereBootloaderFileBytes : kAdaBootloaderFileBytes;
        put<uint32_t>(boot.header.data(), 20, ampere ? 0x6000 : 0x9000);
        put<uint32_t>(boot.header.data(), 24 + 28, 0x8a51);
        const uint32_t boot_regions[] = {0, 0x800, 0x800, ampere ? 0x1000U : 0x4000U,
                                        ampere ? 0x1800U : 0x4800U, 0x2900};
        memcpy(boot.header.data() + 24 + 32, boot_regions, sizeof(boot_regions));
        const uint32_t header[] = {0x10de, 1, ampere ? 0xf000U : 0xe200U, 0x18, 0x378, ampere ? 0xec00U : 0xde00U,
                                    0x3c, 0x300, 0x33c, 0x340, 0x344, 0x0c, 0x350, 0x354, 0x24};
        const uint32_t data = ampere ? 0x8a00 : 0x7e00;
        const uint32_t metadata[] = {data + 0x10, 0, 1, 1, 3, 2};
        const uint32_t dma[] = {0, 0x100, data, ampere ? 0x6200U : 0x6000U, 1, 0x100, data - 0x100, 0x100, 0};
        memcpy(booter.header.data(), header, sizeof(header));
        memset(booter.header.data() + 60, 0x29, kFalconSignatureBytes);
        memset(booter.header.data() + 60 + kFalconSignatureBytes, 0x37, kFalconSignatureBytes);
        memcpy(booter.header.data() + 0x33c, metadata, sizeof(metadata));
        memcpy(booter.header.data() + 0x354, dma, sizeof(dma));
    }

    FalconBootFiles view() { return {gsp.view(), boot.view(), booter.view()}; }
};

struct TuringFiles
{
    File gsp = elf(true, kTuringGspFileBytes, 0xa7, {{4096, kTuringGspImageBytes, ".fwimage"},
                   {4096 + kTuringGspImageBytes, 4096, ".fwsignature_tu10x"},
                   {8192 + kTuringGspImageBytes, 4096, ".fwsignature_tu11x"}, {1024, 8, ".fwversion"}});
    File boot{kTuringBootloaderFileBytes, Bytes(100), 0xb8};
    File booter = make_booter(false);
    File alternate = make_booter(true);
    File loader{kTuringLoaderFileBytes, Bytes(0x300, 0xcc), 0};

    TuringFiles()
    {
        memcpy(gsp.header.data() + 1024, "570.190", 8);
        const uint32_t header[] = {0x10de, 1, 0x1100, 0x18, 100, 0x1000, 4, 0, 0x488, 0x488, 0x10};
        memcpy(boot.header.data(), header, sizeof(header));
    }

    static File make_booter(bool alternate)
    {
        const uint32_t image_bytes = alternate ? 0xe600 : 0xe700;
        const uint32_t dmem = image_bytes - 0x6200;
        File file{image_bytes + 0x88, Bytes(0x88), 0xa1};
        const uint32_t header[] = {0x10de, 1, image_bytes + 256, 24, 0x88, image_bytes,
                                   60, 16, 76, 80, 84, 12, 96, 100, 36};
        const uint32_t metadata[] = {dmem + 0x200, 0, 0, 1, 13, 1};
        const uint32_t dma[] = {0, 0x100, dmem, 0x6200, 1, 0x100, dmem - 0x100, 0x100, 0};
        memcpy(file.header.data(), header, sizeof(header));
        memset(file.header.data() + 60, alternate ? 0x39 : 0x29, 16);
        memcpy(file.header.data() + 76, metadata, sizeof(metadata));
        memcpy(file.header.data() + 100, dma, sizeof(dma));
        return file;
    }

    FalconBootFiles view() { return {gsp.view(), boot.view(), booter.view(), alternate.view(), loader.view()}; }
};

File falcon_rom(bool extended, bool legacy = false)
{
    File rom{0x4000, Bytes(0x4000), 0};
    auto *raw = rom.header.data();
    const uint32_t start = extended ? 0x2000 : 0;
    const uint32_t adjustment = extended ? 512 : 0;
    auto pcir = [&](uint32_t offset, uint16_t blocks, uint8_t type, bool last) {
        auto *data = raw + start + offset;
        put<uint16_t>(data, 0, 0xaa55);
        put<uint16_t>(data, 24, 0x20);
        memcpy(data + 0x20, "PCIR", 4);
        put<uint16_t>(data, 0x24, 0x10de);
        put<uint16_t>(data, 0x2a, 0x18);
        put<uint16_t>(data, 0x30, blocks);
        data[0x34] = type;
        data[0x35] = last ? 0x80 : 0;
    };
    if (extended)
    {
        put<uint32_t>(raw, 0, 0x4947564e);
        raw[5] = 3;
        put<uint32_t>(raw, 8, 0x10);
        put<uint32_t>(raw, 0x10, 0x100);
        memcpy(raw + 0x1100, "RFRD", 4);
        put<uint32_t>(raw, 0x1108, start);
        pcir(0, 16, 0, true);
        memcpy(raw + start + 0x40, "NPDE", 4);
        put<uint16_t>(raw, start + 0x44, 0x101);
        put<uint16_t>(raw, start + 0x46, 12);
        put<uint16_t>(raw, start + 0x48, 4);
        pcir(0x800, 1, 3, false);
        pcir(0xa00, 11, 0xe0, true);
    }
    else
        pcir(0, 16, 0, true);

    auto *bit = raw + start + 509; // Crosses the ROM scan window boundary.
    memcpy(bit, "\xff\xb8" "BIT", 6);
    bit[8] = 12;
    bit[9] = extended ? 8 : 6;
    bit[10] = 1;
    for (unsigned i = 0; i < 11; ++i) bit[11] -= bit[i];
    bit[12] = 0x70;
    bit[13] = 2;
    put<uint16_t>(bit, 14, 4);
    put<uint16_t>(bit, 16, 0x240);
    put<uint32_t>(raw, start + 0x240, 0x880);
    auto *table = raw + start + adjustment + 0x880;
    table[0] = 1;
    table[1] = table[2] = 6;
    table[3] = 1;
    table[6] = 0x85;
    put<uint32_t>(table, 8, 0x900);
    auto *desc = raw + start + adjustment + 0x900;
    uint8_t *dmem;
    if (legacy)
    {
        const uint32_t fields[] = {(60U << 16) | 0x201, 0xb15, 0xb15, 0, 0x10, 0, 0x380,
                                   0x800, 0x900, 0x280, 0x394, 0, 0x781, 0, 0};
        memcpy(desc, fields, sizeof(fields));
        memset(desc + sizeof(fields), 0x91, 0x380);
        dmem = desc + sizeof(fields) + 0x394;
    }
    else
    {
        constexpr uint32_t descriptor_bytes = 44 + 2 * kFalconSignatureBytes;
        put<uint32_t>(desc, 0, (descriptor_bytes << 16) | 0x301);
        put<uint32_t>(desc, 4, 0x900);
        put<uint32_t>(desc, 8, 0x200);
        put<uint32_t>(desc, 12, 0x10);
        put<uint32_t>(desc, 20, 0x100);
        put<uint32_t>(desc, 24, 0x800);
        put<uint32_t>(desc, 32, 0x800);
        put<uint16_t>(desc, 36, 0x20);
        desc[38] = 8;
        desc[39] = 2;
        put<uint16_t>(desc, 40, 5);
        memset(desc + 44, 0x51, kFalconSignatureBytes);
        memset(desc + 44 + kFalconSignatureBytes, 0x63, kFalconSignatureBytes);
        dmem = desc + descriptor_bytes + 0x100;
    }
    const uint8_t header[] = {1, 4, 8, 2};
    memcpy(dmem + 0x10, header, sizeof(header));
    put<uint32_t>(dmem, 0x1c, 4);
    put<uint32_t>(dmem, 0x20, 0x80);
    put<uint32_t>(dmem, 0x88, 0x100);
    put<uint32_t>(dmem, 0x8c, 48);
    return rom;
}

void firmware_test()
{
    Files files;
    files.gsp.max_read = 11;
    files.fmc.max_read = 3;
    FirmwareLayout layout{};
    assert(!parse_firmware(files.view(), layout));
    assert(layout.image.bytes == kGspImageBytes && layout.bootloader.offset == 108);
    assert(layout.boot_code == 0xb200 && layout.boot_data == 0xa00 && layout.boot_manifest == 0);
    assert(layout.fmc_hash[47] == 0xd1 && layout.fmc_signature[95] == 0xd2 && layout.fmc_key[96] == 0xd3);

    auto invalid = files;
    put<uint64_t>(invalid.gsp.header.data(), 40, UINT64_MAX - 3);
    assert(parse_firmware(invalid.view(), layout) == kGspFile && !layout.image.bytes);
    invalid = files;
    put<uint32_t>(invalid.gsp.header.data(), 64 + 3 * 64, 1); // Duplicate .fwimage
    assert(parse_firmware(invalid.view(), layout) == kGspFile);
    invalid = files;
    put<uint64_t>(invalid.gsp.header.data(), 64 + 3 * 64 + 24, 4096); // Overlapping payloads
    assert(parse_firmware(invalid.view(), layout) == kGspFile);
    invalid = files;
    put<uint32_t>(invalid.boot.header.data(), 24 + 48, UINT32_MAX);
    assert(parse_firmware(invalid.view(), layout) == kBootloaderFile);
    invalid = files;
    invalid.fmc.bytes--;
    assert(parse_firmware(invalid.view(), layout) == kFmcFile);
    invalid = files;
    invalid.fmc.fail_at = 390;
    assert(parse_firmware(invalid.view(), layout) == kFmcFile);
    uint8_t sample[8];
    assert(!read_firmware(files.gsp.view(), {UINT64_MAX, 8}, sample));
    assert(read_firmware(files.gsp.view(), {4096, 8}, sample) && sample[7] == 0xa7);
}

void ada_firmware_test()
{
    FalconFiles files;
    files.booter.max_read = 9;
    FalconBootLayout firmware{};
    assert(!parse_falcon_firmware(files.view(), GspArchitecture::Ada, firmware));
    assert(firmware.gsp.bootloader.bytes == 0x9000 && firmware.gsp.boot_code == 0x4800);
    assert(firmware.booter.image.offset == 0x378 && firmware.booter.signature_offset == 0x7e10);
    assert(firmware.booter.data_offset == 0x7e00 && firmware.booter.code_bytes == 0x7d00);
    assert(firmware.booter.ucode_id == 3 && firmware.booter.engine_mask == 1);
    auto invalid = files;
    invalid.gsp.header[1024] = '6';
    assert(parse_falcon_firmware(invalid.view(), GspArchitecture::Ada, firmware) == kGspFile && !firmware.gsp.image.bytes);
    invalid = files;
    put<uint32_t>(invalid.booter.header.data(), 0x33c, 0xde00 - 16);
    assert(parse_falcon_firmware(invalid.view(), GspArchitecture::Ada, firmware) == kAdaBooterFile && !firmware.booter.image.bytes);
    invalid = files;
    put<uint32_t>(invalid.booter.header.data(), 0x354 + 20, 0x7e00);
    assert(parse_falcon_firmware(invalid.view(), GspArchitecture::Ada, firmware) == kAdaBooterFile);
    invalid = files;
    invalid.booter.fail_at = 0x350;
    assert(parse_falcon_firmware(invalid.view(), GspArchitecture::Ada, firmware) == kAdaBooterFile);

    FalconVbiosLayout layout{};
    for (const bool extended : {false, true})
    {
        auto rom = falcon_rom(extended);
        rom.max_read = 7;
        const uint32_t desc = extended ? 0x2b00 : 0x900;
        assert(parse_falcon_vbios(rom.view(), layout));
        assert(layout.fwsec.image.offset == desc + 44 + 2 * kFalconSignatureBytes);
        assert(layout.fwsec.signatures.bytes == 2 * kFalconSignatureBytes);
        assert(layout.fwsec.code_bytes == 0x100 && layout.fwsec.code_entry == 0x800);
        assert(layout.fwsec.data_bytes == 0x800 && layout.fwsec.signature_offset == 0x300);
        assert(layout.command_offset == 0x100 && layout.command_selector_offset == 0xac);
        assert(layout.signature_versions == 5);
        rom.header[desc + 1] = 2;
        assert(!parse_falcon_vbios(rom.view(), layout) && !layout.fwsec.image.bytes);
    }
    for (const uint8_t version : {1, 2})
    {
        auto rom = falcon_rom(true);
        rom.header[5] = version;
        put<uint16_t>(rom.header.data(), 6, 0x8020); // Fixed size occupies only 15 bits.
        put<uint32_t>(rom.header.data(), 0x24, 0x2000);
        assert(parse_falcon_vbios(rom.view(), layout));
        assert(layout.fwsec.image.offset == 0x2b00 + 44 + 2 * kFalconSignatureBytes);
    }
    auto rom = falcon_rom(false);
    put<uint16_t>(rom.header.data(), 0x30, 0);
    assert(!parse_falcon_vbios(rom.view(), layout));
    rom = falcon_rom(false);
    rom.header[509 + 11] ^= 1;
    assert(!parse_falcon_vbios(rom.view(), layout));
    rom = falcon_rom(false);
    const uint32_t mapper = 0x900 + 44 + 2 * kFalconSignatureBytes + 0x100 + 0x80;
    put<uint32_t>(rom.header.data(), mapper + 8, 0x200);
    assert(!parse_falcon_vbios(rom.view(), layout));
    rom = falcon_rom(false);
    put<uint32_t>(rom.header.data(), mapper + 8, 0x7f0);
    assert(!parse_falcon_vbios(rom.view(), layout));
}

void actual_firmware_test(int count, char *const *paths, GspArchitecture architecture)
{
    assert(count == (architecture == GspArchitecture::Turing ? 5 : 3));
    FirmwareFile files[5]{};
    for (int i = 0; i < count; ++i)
    {
        FILE *file = fopen(paths[i], "rb");
        assert(file && !fseek(file, 0, SEEK_END));
        const long bytes = ftell(file);
        assert(bytes > 0);
        files[i] = {file, uint64_t(bytes), [](void *ctx, uint64_t offset, void *dst, size_t size) -> size_t {
            auto *stream = static_cast<FILE *>(ctx);
            if (fseek(stream, long(offset), SEEK_SET)) return 0;
            return fread(dst, 1, size, stream);
        }};
    }
    if (architecture == GspArchitecture::Turing)
    {
        const FalconBootFiles input{files[0], files[1], files[2], files[3], files[4]};
        FalconBootLayout layout{};
        for (bool tu11x : {false, true})
        {
            const char *error = parse_falcon_firmware(input, architecture, layout, tu11x);
            if (error) fprintf(stderr, "Rejected signed Turing fixture %s\n", error);
            assert(!error);
            assert(layout.gsp.image.offset == 64 && layout.gsp.image.bytes == 0x1b8eea0);
            assert(layout.gsp.image_signature.offset == (tu11x ? 0x1b8ff0cU : 0x1b90f0cU));
            assert(layout.gsp.bootloader.offset == 100 && layout.gsp.bootloader.bytes == 4096);
            assert(layout.booter.signature_offset == (tu11x ? 0x8600U : 0x8700U));
            assert(layout.booter.signatures.offset == 60 && layout.booter.signatures.bytes == 16);
        }
    }
    else if (architecture != GspArchitecture::Blackwell)
    {
        const bool ampere = architecture == GspArchitecture::Ampere;
        FalconBootLayout layout{};
        const char *error = parse_falcon_firmware({files[0], files[1], files[2]}, architecture, layout);
        if (error) fprintf(stderr, "Rejected signed fixture %s\n", error);
        assert(!error);
        assert(layout.gsp.image.offset == 64 && layout.gsp.image_signature.offset == (ampere ? 0x3d2206c : 0x3d2106c));
        assert(layout.gsp.bootloader.offset == 108 && layout.booter.image.offset == 0x378);
        assert(layout.gsp.boot_code == (ampere ? 0x1800U : 0x4800U));
        assert(layout.booter.signature_offset == (ampere ? 0x8a10U : 0x7e10U));
        const auto other = ampere ? GspArchitecture::Ada : GspArchitecture::Ampere;
        assert(parse_falcon_firmware({files[0], files[1], files[2]}, other, layout) ==
               (ampere ? kAdaBootloaderFile : kAmpereBootloaderFile));
    }
    else
    {
        FirmwareLayout layout{};
        const char *error = parse_firmware({files[0], files[1], files[2]}, layout);
        if (error) fprintf(stderr, "Rejected signed fixture %s\n", error);
        assert(!error);
        assert(layout.image.offset == 64 && layout.bootloader.offset == 108 && layout.fmc.offset == 0x244);
    }
    for (int i = 0; i < count; ++i)
        fclose(static_cast<FILE *>(files[i].context));
}

uint32_t checksum(const uint8_t *bytes, size_t length)
{
    assert(!(length & 3));
    uint32_t value = 0;
    for (size_t i = 0; i < length; i += 4)
        value ^= get<uint32_t>(bytes, i);
    return value;
}

void status_header(uint8_t *status, unsigned write)
{
    const uint32_t header[8] = {0, 0x40000, 4096, 63, write, 1, 32, 4096};
    memcpy(status, header, sizeof(header));
}

void status_record(uint8_t *record, uint32_t function, uint32_t sequence, uint32_t size, uint32_t result,
                   uint32_t rpc_sequence = 0, uint32_t private_result = 0)
{
    put(record, 36, sequence);
    put<uint32_t>(record, 40, (size + 4095) / 4096);
    put<uint32_t>(record, 48, 0x03000000);
    put<uint32_t>(record, 52, 0x43505256);
    put<uint32_t>(record, 56, size - 48);
    put(record, 60, function);
    put(record, 64, result);
    put(record, 68, private_result);
    put(record, 72, rpc_sequence);
    put(record, 32, checksum(record, size));
}

struct DelayedQueueRecord
{
    uint8_t *commands, *status;
    const uint8_t *tail;
    size_t tail_bytes;
    unsigned waits{};
};

DelayedQueueRecord *delayed_queue_record;
uint8_t *status_word_to_update;

void queue_snapshot_test()
{
    Bytes commands(kGspQueueBytes), status(kGspQueueBytes);
    GspQueue::ReceiveStorage snapshot;
    GspQueue queue;
    queue.initialize(commands.data(), status.data(), snapshot);
    uint8_t *record = status.data() + kPageBytes;
    put<uint32_t>(record, 80, 0x13572468);
    status_record(record, 65, 0, 84, 0);
    status_header(status.data(), 1);

    // Model a DMA word reaching memory as the host reads the first payload
    // word. The corresponding checksum has yet to reach the queue.
    status_word_to_update = record + 80;
    GspRpcResponse response{};
    assert(queue.receive(response) == G2D_DEVICE_LOST);
    assert(!status_word_to_update && get<uint32_t>(commands.data(), 32) == 0 && !response.payload);

    put<uint32_t>(record, 32, 0);
    status_record(record, 65, 0, 84, 0);
    assert(queue.receive(response) == G2D_OK);
    assert(response.function == 65 && response.payload_bytes == 4 && get<uint32_t>(commands.data(), 32) == 1);
    // The producer owns the slot again. The already verified reply is stable.
    put<uint32_t>(record, 80, 0);
    assert(response.payload[0] == 0x24681357);
    puts("PASS NVIDIA GSP verifies the same status payload it uses");
}

void queue_test()
{
    Bytes commands(kGspQueueBytes), status(kGspQueueBytes);
    GspQueue::ReceiveStorage snapshot;
    GspQueue queue;
    queue.initialize(commands.data(), status.data(), snapshot);
    GspRpcResponse response{};
    assert(queue.receive(response) == G2D_PENDING);
    put<uint32_t>(commands.data(), 16, 62);
    const uint32_t one_word = 0x24681357;
    uint32_t rpc_sequence = 99;
    assert(queue.send(72, &one_word, sizeof(one_word), &rpc_sequence) == G2D_BUSY && rpc_sequence == 99);
    put<uint32_t>(status.data(), 32, 62);
    Bytes payload(5000, 0x7e);
    assert(queue.send(72, payload.data(), payload.size()) == G2D_OK);
    assert(get<uint32_t>(commands.data(), 16) == 1);
    uint8_t *last = commands.data() + 63 * 4096;
    uint8_t *first = commands.data() + 4096;
    assert(get<uint32_t>(last, 40) == 2 && get<uint32_t>(last, 60) == 72);
    assert(last[4095] == 0x7e && first[983] == 0x7e && first[984] == 0);
    assert((checksum(last, 4096) ^ checksum(first, 984)) == 0);
    assert(queue.send(65, nullptr, 0, &rpc_sequence) == G2D_OK && rpc_sequence == 0);
    assert(get<uint32_t>(commands.data() + 8192, 36) == 1 && get<uint32_t>(commands.data() + 8192, 72) == 0);
    assert(queue.send(65, nullptr, 0, &rpc_sequence) == G2D_OK && rpc_sequence == 1);
    assert(get<uint32_t>(commands.data() + 12288, 36) == 2 && get<uint32_t>(commands.data() + 12288, 72) == 1);

    Bytes wrapped(5080, 0);
    memset(wrapped.data() + 80, 0x34, 5000);
    wrapped.back() = 0xb4;
    status_record(wrapped.data(), 65, 0, wrapped.size(), 0, rpc_sequence);
    // The message crosses the ring boundary. First only its first page is
    // advertised. The full cursor then arrives before the remaining bytes.
    status_header(status.data(), 0);
    put<uint32_t>(commands.data(), 32, 62);
    memcpy(status.data() + 63 * 4096, wrapped.data(), 4096);
    DelayedQueueRecord delivery{commands.data(), status.data(), wrapped.data() + 4096, 984};
    delayed_queue_record = &delivery;
    assert(queue.receive(response) == G2D_OK && response.function == 65 && response.sequence == rpc_sequence);
    assert(!delayed_queue_record && delivery.waits == 2);
    assert(response.payload_bytes == 5000 && !memcmp(response.payload, wrapped.data() + 80, response.payload_bytes));
    assert(get<uint32_t>(commands.data(), 32) == 1);

    uint8_t *stale = status.data() + 8192;
    put(stale, 80, 0x12345678U);
    status_record(stale, 65, 1, 84, 0xabc, rpc_sequence - 1);
    put<uint32_t>(status.data(), 16, 2);
    assert(queue.receive(response) == G2D_OK && response.sequence == rpc_sequence - 1);
    assert(response.payload_bytes == 4 && response.payload[0] == 0x12345678);

    uint8_t *bad = status.data() + 12288;
    status_record(bad, 0x1001, 2, 80, 0);
    put<uint32_t>(status.data(), 16, 3);
    bad[32] ^= 1;
    assert(queue.receive(response) == G2D_DEVICE_LOST && get<uint32_t>(commands.data(), 32) == 2);
    assert(response.function == 65 && response.sequence == rpc_sequence - 1);
    bad[32] ^= 1;
    put<uint32_t>(bad, 56, UINT32_MAX);
    assert(queue.receive(response) == G2D_DEVICE_LOST);
    put<uint32_t>(status.data(), 16, 63);
    assert(queue.receive(response) == G2D_DEVICE_LOST);

    queue.initialize(commands.data(), status.data(), snapshot);
    put<uint32_t>(commands.data(), 32, 60);
    Bytes duplicate(5080, 0);
    put(duplicate.data(), 80, 0xbeefdeadU);
    status_record(duplicate.data(), 0x1002, 0, duplicate.size(), 0);
    memcpy(status.data() + 61 * kPageBytes, duplicate.data(), duplicate.size());
    status_header(status.data(), 62);
    assert(queue.receive(response) == G2D_OK && response.function == 0x1002);

    // The producer cursor can reach an old-looking slot before the DMA
    // replaces its contents. Leave it unread until the next record is proven.
    memcpy(status.data() + 63 * kPageBytes, duplicate.data(), kPageBytes);
    memcpy(status.data() + kPageBytes, duplicate.data() + kPageBytes, duplicate.size() - kPageBytes);
    status_header(status.data(), 1);
    assert(queue.receive(response) == G2D_BUSY);
    assert(get<uint32_t>(commands.data(), 32) == 62);

    // The valid expected reply proves the wrapped two-page record was a
    // duplicate. Never dispatch that old CPU sequencing event again.
    uint8_t *fresh = status.data() + 2 * kPageBytes;
    put(fresh, 80, 0x11223344U);
    status_record(fresh, 65, 1, 84, 0, rpc_sequence);
    status_header(status.data(), 2);
    fresh[80] ^= 1;
    assert(queue.receive(response) == G2D_BUSY);
    assert(get<uint32_t>(commands.data(), 32) == 62);
    fresh[80] ^= 1;
    assert(queue.receive(response) == G2D_OK);
    assert(response.function == 65 && response.sequence == rpc_sequence && response.payload[0] == 0x11223344U);
    assert(get<uint32_t>(commands.data(), 32) == 2);

    uint8_t *ahead = status.data() + 3 * kPageBytes;
    status_record(ahead, 65, 3, 80, 0);
    status_record(ahead + kPageBytes, 65, 2, 80, 0);
    status_header(status.data(), 4);
    assert(queue.receive(response) == G2D_DEVICE_LOST && get<uint32_t>(commands.data(), 32) == 2);
}

enum class Case
{
    Ready,
    ActiveWpr,
    FspOffline,
    FspSlow,
    FspPoweringUp,
    FspStartsWithActiveWpr,
    FspWprUnreadable,
    ShortRead,
    DmaFailure,
    StaleMailbox,
    NoFspAck,
    BadAck,
    FspError,
    NoGspEvent,
    AdvisoryXidBeforeReady,
    RuntimeCpuSequence,
    GspAccessDelay,
    GspTargetMaskTimeout,
    GspPrivilegeTimeout,
    GspFmcError,
    GspInactive,
    CpuSequencer,
    CpuSequenceReady,
    CpuSequenceTruncated,
    CpuSequenceRegister,
    CpuSequenceUnaligned,
    CpuSequenceSaveSlot,
    CpuSequenceCoreReset,
    CpuSequenceResume,
    CpuSequenceDelay,
    CpuSequencePoll,
    CpuSequenceAfterInit,
    CpuSequenceDuringGuest,
    GuestVersionRejected,
    GuestVersionChanged,
    GuestVersionTruncated,
    GuestExtensionStale,
    GuestExtensionRejected,
    GuestExtensionTimeout,
    StaticInfoStale,
    StaticInfoTruncated,
    StaticInfoBadVram,
    StalePci,
    StaleBar,
    DecodeIgnored,
    PowerD2,
    BadPowerList,
    Console,
    ConsoleTooSmall,
    ConsoleOverlap,
    ConsoleInactive,
    ConsoleStopped,
    ConsoleSlowCounter,
    ConsoleReadFaultBefore,
    ConsoleReadFaultAfter,
    ConsoleCounterReset
};

constexpr uint64_t kFspStartupDelayNs = 80'000'000;
constexpr uint64_t kSlowConsolePeriodNs = 120'000'000;

struct Board
{
    uint16_t pci_id = 0x2d59;
    uint32_t boot42 = 0x1b6000a1;
    uint32_t vram_mib = 8192;
    uint32_t model = 206;
};

enum class FalconCase
{
    Preflight,
    Ready,
    Active,
    UnreadableHeads,
    GfwBusy,
    UploadNotStarted,
    UploadStuck,
    FwsecTimeout,
    FrtsRejected,
    BadFrtsAddress,
    ResetStuck,
    Sec2Rejected,
    NoGspEvent,
    CpuSequence,
    Console,
    ConsoleInvalidSize,
    ConsoleNoDecode,
    ConsoleNoHead,
    ConsoleBar1Virtual,
    ConsoleBar1Moved,
    ConsoleRegionShifted,
    ConsoleRegionNotScanout,
    ConsoleHeadStopped
};

enum class PowerBehavior
{
    Normal,
    IgnoreWake,
    IgnoreSleep,
    IgnoreMasterDisable,
    LoseIdentity,
    MoveBar,
    ResetConfig,
    IgnoreBarRestore
};

constexpr uint32_t kSleepingControl = 0x3d00850b; // NoSoftReset, a pending PME and selected data.
constexpr std::array<uint32_t, 6> kAssignedBars{0xa0000000, 0xc000000c, 1, 0xd0000000, 0, 0};
constexpr uint32_t kTestReg = 0x400000, kTestPollReg = 0x400004;
constexpr uint32_t kTestSeed = 0xcafefa0f, kTestModified = (kTestSeed & ~0xffU) | 0xa2;
constexpr uint32_t kRuntimeRpcInput = 0x183467b0, kRuntimeRpcOutput = 0xd0218a67;
constexpr uint16_t kTestSegment = 2;
constexpr uint8_t kTestBus = 1, kTestSlot = 7, kTestFunction = 3;

struct FalconModel
{
    uint32_t engine = 0, bcr = 1, cpu = 0x50, resets = 0;
    uint32_t destination = 0, offset = 0, imem_blocks = 0, dmem_blocks = 0;
    uint32_t brom_signature = 0, brom_id = 0, brom_engine = 0, brom_algorithm = 0, entry = 0;
    uint64_t dma_base = 0, last_dma_read = 0, mailbox = 0;
    uint32_t imem_position = 0;
    bool imem_secure = false, loader_translation = false;
    Bytes dmem;
};

constexpr uint32_t kTestEepromGrant = 0x1400;
constexpr uint32_t kTestEepromValid = 1U << 3, kTestEepromRequest = 1U << 4, kTestEepromAllow = 1U << 5;

struct Device
{
    Case scenario;
    Board board;
    uint64_t now = 0, next_physical = 0x10000000;
    uint32_t config_command = 0x58000002;
    uint32_t config_writes = 0, map_reads = 0, map_writes = 0, fsp_tail = 0, reply_tail = 0;
    uint32_t power_control = 0, power_writes = 0;
    std::array<uint32_t, 6> config_bars = kAssignedBars;
    uint32_t bar_writes = 0;
    uint64_t config_ready = 0;
    PowerBehavior power_behavior = PowerBehavior::Normal;
    uint32_t emem_mode = 0, reply_index = 0, allocations = 0;
    uint32_t gsp_os_writes = 0, gsp_mailbox_reads = 0, gsp_args_reads = 0, gsp_cpu_reads = 0;
    uint64_t cot_sent_ns = 0, fmc_arguments = 0;
    uint32_t fwsec_fuse = 2, sec2_fuse = 1;
    uint8_t *commands = nullptr, *status = nullptr;
    uint32_t init_entries = 1, init_records = 1;
    uint32_t guest_entries = 0, guest_records = 0;
    uint32_t extension_entries = 0, extension_records = 0;
    uint32_t sequence_value = 0, sequence_writes = 0, sequence_reads = 0;
    uint32_t sequence_core_step = 0;
    uint64_t sequence_began = 0;
    bool doorbell = false;
    std::vector<uint32_t> command;
    std::vector<GpuDmaBuffer> memory;
    Bytes rom;
    uint32_t eeprom_status = 0, eeprom_reply = 0, eeprom_reads = 0, eeprom_writes = 0, rom_reads = 0;
    uint64_t eeprom_reply_ns = UINT64_MAX;
    FalconCase falcon_case = FalconCase::Preflight;
    GspArchitecture falcon_architecture = GspArchitecture::Ada;
    FalconModel gsp, sec2;
    uint32_t wpr_low = 0, wpr_high = 0, frts_status = 0;
    uint64_t last_gsp_allocation = 0;
    bool riscv_active = false;
    uint32_t response[5] = {0xc0000000, 0x1510de7e, 0, 0x14, 0};

    Device(Case mode, Board hardware) : scenario(mode), board(hardware) {}

    bool ampere() const { return falcon_architecture == GspArchitecture::Ampere; }
    bool turing() const { return falcon_architecture == GspArchitecture::Turing; }

    uint64_t console_request() const
    {
        if (falcon_case == FalconCase::ConsoleInvalidSize) return 0x1ff000;
        return scenario >= Case::Console || falcon_case >= FalconCase::Console ? 0x200000 : 0;
    }
    uint32_t pci_identity() const { return (uint32_t(board.pci_id) << 16) | 0x10de; }

    uint8_t *address(uint64_t physical)
    {
        for (const auto &chunk : memory)
            if (physical >= chunk.physical && physical - chunk.physical < chunk.bytes)
                return static_cast<uint8_t *>(chunk.data) + (physical - chunk.physical);
        assert(false && "Firmware attempted DMA to an unowned address");
        return nullptr;
    }

    const uint8_t *check_libos(uint64_t physical, bool legacy)
    {
        constexpr uint64_t ids[]{0x4c4f47494e4954ULL, 0x4c4f47494e5452ULL, 0x4c4f47524dULL,
                                 0x4c4f474d4e4f43ULL, 0x4c4f474b524e4cULL};
        const auto *table = address(physical);
        const uint32_t count = legacy ? 4 : 5;
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto *descriptor = table + i * 32;
            const uint64_t base = get<uint64_t>(descriptor, 8);
            assert(get<uint64_t>(descriptor, 0) == ids[i] && (base & 4095) == 0);
            assert(get<uint64_t>(descriptor, 16) == 0x10000 && descriptor[24] == 1 && descriptor[25] == 1);
            const auto *log = address(base);
            assert(!get<uint64_t>(log, 0));
            for (uint32_t page = 0; page < 16; ++page)
                assert(get<uint64_t>(log, (page + 1) * 8) == base + page * 4096);
        }
        const auto *rm = table + count * 32;
        assert(get<uint64_t>(rm, 0) == 0x524d41524753ULL && get<uint64_t>(rm, 16) == 4096);
        assert(rm[24] == 1 && rm[25] == 1);
        assert(std::all_of(rm + 32, rm + 64, [](uint8_t byte) { return byte == 0; }));
        return address(get<uint64_t>(rm, 8));
    }

    uint32_t gsp_control() const
    {
        assert(doorbell && reply_index == 5 && !reply_tail);
        if (scenario == Case::GspTargetMaskTimeout) return 0xbadf4103;
        if (scenario == Case::GspPrivilegeTimeout || scenario == Case::GspFmcError) return 0x2400;
        if (scenario == Case::GspAccessDelay)
        {
            const uint64_t elapsed = now - cot_sent_ns;
            if (elapsed < 2000000) return 0;
            if (elapsed < 4000000) return 0xbadf4103;
            if (elapsed < 6000000) return 0x2400;
        }
        return 0x400;
    }

    void publish_gsp_ready()
    {
        if (scenario == Case::AdvisoryXidBeforeReady)
        {
            auto *record = status + 4096;
            put<uint32_t>(record, 80, 154); // Recovery-action summary.
            put<uint32_t>(record, 88, 0xffffffff);
            status_record(record, 0x1006, 0, 80 + 272, 0);
            init_entries = init_records = 2;
        }
        const bool legacy_core = falcon_case == FalconCase::CpuSequence;
        if (legacy_core || (scenario >= Case::CpuSequencer && scenario <= Case::CpuSequencePoll))
        {
            auto *record = status + 4096;
            if (scenario == Case::CpuSequencer)
            {
                status_header(status, 1);
                status_record(record, 0x1002, 0, 80, 0);
                return;
            }
            std::vector<uint32_t> script{0, kTestReg, kTestSeed};
            switch (scenario)
            {
            case Case::Ready:
                assert(legacy_core);
                script = {5, 6, 7};
                break;
            case Case::CpuSequenceReady:
                // The write appears in element one. Modify, poll and store
                // follow in the second element of the same firmware message.
                for (uint32_t i = 0; i < 550; ++i)
                    script.insert(script.end(), {3, 0});
                script.insert(script.end(), {1, kTestReg, 0xff, 0xa2, 3, 250,
                                            2, kTestPollReg, 1, 1, 3000, 0x1234, 4, kTestReg, 7});
                break;
            case Case::CpuSequenceTruncated: script.insert(script.end(), {1, kTestReg, 0xff}); break;
            case Case::CpuSequenceRegister: script.insert(script.end(), {0, kBootBarBytes, 0}); break;
            case Case::CpuSequenceUnaligned: script.insert(script.end(), {0, kTestReg + 2, 0}); break;
            case Case::CpuSequenceSaveSlot: script.insert(script.end(), {4, kTestReg, 8}); break;
            case Case::CpuSequenceCoreReset: script.push_back(5); break;
            case Case::CpuSequenceResume: script.push_back(8); break;
            case Case::CpuSequenceDelay: script.insert(script.end(), {3, 11000000}); break;
            case Case::CpuSequencePoll:
                script.insert(script.end(), {2, kTestPollReg, 1, 1, 250, 0x1234});
                break;
            default: assert(false);
            }
            constexpr uint32_t command_offset = 80 + 40;
            put(record, 80, uint32_t(script.size() + 1024));
            put(record, 84, uint32_t(script.size()));
            memcpy(record + command_offset, script.data(), script.size() * sizeof(script[0]));
            const uint32_t bytes = command_offset + script.size() * sizeof(script[0]);
            status_record(record, 0x1002, 0, bytes, 0);
            init_entries = (bytes + 4095) / 4096 + 1;
            init_records = 2;
        }
        status_header(status, init_entries);
        status_record(status + init_entries * 4096, 0x1001, init_records - 1, 80, 0);
        put<uint32_t>(status, 32, 2);
    }

    void exchange()
    {
        assert(config_command & 4);
        assert(command.size() == 217 && fsp_tail == 864);
        const auto *packet = reinterpret_cast<const uint8_t *>(command.data());
        assert(get<uint32_t>(packet, 0) == 0xc0000000 && get<uint32_t>(packet, 4) == 0x1410de7e);
        assert(get<uint16_t>(packet, 8) == 2 && get<uint16_t>(packet, 10) == 860);
        assert(get<uint64_t>(packet, 32) == 0x1c00000 && get<uint32_t>(packet, 40) == 0x100000);
        assert(packet[44] == 0xd1 && packet[92 + 96] == 0xd3 && packet[92 + 97] == 0 && packet[476] == 0xd2);
        const auto *fmc = address(get<uint64_t>(packet, 12));
        assert(fmc[0] == 0xc9 && fmc[kFmcImageBytes - 1] == 0xc9);

        cot_sent_ns = now;
        fmc_arguments = get<uint64_t>(packet, 860);
        const auto *args = address(fmc_arguments);
        assert(get<uint32_t>(args, 8) == 1 && get<uint32_t>(args, 12) == 256 && args[36] == 1);
        const auto *wpr = address(get<uint64_t>(args, 16));
        assert(get<uint64_t>(wpr, 0) == 0xdc3aae21371a60b3ULL && get<uint64_t>(wpr, 24) == kGspImageBytes);
        assert(get<uint32_t>(wpr, 244) == 0x1820000 && get<uint64_t>(wpr, 48) == 0xb200);
        assert(get<uint64_t>(wpr, 56) == 0xa00 && get<uint64_t>(wpr, 64) == 0);
        assert(*address(get<uint64_t>(wpr, 32)) == 0xb8 && *address(get<uint64_t>(wpr, 72)) == 0xa7);
        auto *root = address(get<uint64_t>(wpr, 16));
        auto *mid = address(get<uint64_t>(root, 0));
        const uint32_t pages = kGspImageBytes / 4096;
        for (uint32_t i = 0; i < pages; ++i)
        {
            auto *leaf = address(get<uint64_t>(mid, 8 * (i / 512)));
            const uint64_t physical = get<uint64_t>(leaf, 8 * (i % 512));
            assert(memory[1 + i / 512].physical + (i % 512) * 4096 == physical);
            assert(*address(physical) == 0xa7);
        }
        assert(get<uint64_t>(root, 8) == 0 && get<uint64_t>(mid, 8 * ((pages + 511) / 512)) == 0);
        assert(get<uint32_t>(args, 40) == 1);
        const auto *gsp = check_libos(get<uint64_t>(args, 48), false);
        const uint64_t shared = get<uint64_t>(gsp, 0);
        const auto *pfns = address(shared);
        assert(get<uint32_t>(gsp, 8) == 129 && get<uint64_t>(gsp, 16) == 4096 &&
               get<uint64_t>(gsp, 24) == 0x41000 && gsp[48] == 1);
        for (unsigned i = 0; i < 129; ++i)
            assert(get<uint64_t>(pfns, i * 8) == shared + i * 4096);
        commands = address(shared + 4096);
        status = address(shared + 0x41000);
        const auto *system = commands + 4096;
        assert(get<uint32_t>(commands, 16) == 2 && checksum(system, 1016) == 0);
        assert(get<uint32_t>(system, 56) == 32 + 936);
        assert(get<uint32_t>(system, 60) == 72 && get<uint64_t>(system, 80 + 32) == 0x02013bULL);
        assert(get<uint32_t>(system, 80 + 80) == 0x92000 && get<uint32_t>(system, 80 + 84) == 4096);
        assert(get<uint32_t>(system, 80 + 88) == pci_identity() && get<uint32_t>(system, 80 + 92) == 0x3ac81043);
        assert(system[80 + 840] == 0 && get<uint64_t>(system, 80 + 920) == 4096);
        assert(get<uint64_t>(system, 80 + 928) == 0);
        assert(get<uint64_t>(system, 80 + 64) == console_request() && system[80 + 896] == bool(console_request()));
        const auto *registry = commands + 8192;
        assert(get<uint32_t>(registry, 60) == 73 && get<uint32_t>(registry, 84) == 1);
        assert(!strcmp(reinterpret_cast<const char *>(registry + 104), "RMForcePcieConfigSave"));

        if (scenario != Case::NoFspAck) reply_tail = 16;
        if (scenario == Case::BadAck) response[3] = 0x20;
        if (scenario == Case::FspError) response[4] = 0x1234;
        if (scenario == Case::Ready || scenario == Case::FspSlow || scenario == Case::FspPoweringUp ||
            scenario == Case::AdvisoryXidBeforeReady || scenario == Case::RuntimeCpuSequence ||
            (scenario >= Case::GspAccessDelay && scenario <= Case::GspInactive) ||
            (scenario >= Case::CpuSequencer && scenario <= Case::StaticInfoStale) || console_request() ||
            scenario == Case::StaticInfoTruncated || scenario == Case::StaticInfoBadVram)
            publish_gsp_ready();
    }

    void guest_info()
    {
        assert(get<uint32_t>(commands, 16) == 3 && get<uint32_t>(commands, 32) == init_entries);
        if (falcon_case == FalconCase::CpuSequence)
            assert(sequence_core_step == 3 && now - sequence_began >= 1200000);
        const auto *request = commands + 3 * 4096;
        assert(get<uint32_t>(request, 36) == 2 && get<uint32_t>(request, 60) == 1);
        assert(get<uint32_t>(request, 56) == 824 && get<uint32_t>(request, 72) == 0 && checksum(request, 872) == 0);
        assert(get<uint32_t>(request, 68) == 0xffffffffU);
        const auto *params = request + 80;
        assert(get<uint32_t>(params, 0) == 0x29 && get<uint32_t>(params, 4) == 0x0c);
        assert(get<uint32_t>(params, 8) == 256 && get<uint32_t>(params, 12) == 256 && get<uint32_t>(params, 16) == 256);
        assert(get<uint32_t>(params, 20) == 36467544);
        assert(!strcmp(reinterpret_cast<const char *>(params + 24), "570.190"));
        assert(!strcmp(reinterpret_cast<const char *>(params + 280), "rel/gpu_drv/r570/r570_00-575"));
        assert(!strcmp(reinterpret_cast<const char *>(params + 536), "XJ380 GSP client"));

        uint32_t cursor = init_entries, sequence = init_records;
        if (scenario == Case::CpuSequenceDuringGuest)
        {
            auto *event = status + (++cursor) * 4096;
            const uint32_t script[]{4, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, kTestReg, kTestSeed};
            memcpy(event + 80, script, sizeof(script));
            status_record(event, 0x1002, sequence++, 80 + sizeof(script), 0);
        }
        auto *reply = status + (++cursor) * 4096;
        put<uint32_t>(reply, 80, 0x29);
        put<uint32_t>(reply, 84, scenario == Case::GuestVersionChanged ? 0x0b : 0x0c);
        const uint32_t rejected = scenario == Case::GuestVersionRejected ? 0x56 : 0;
        status_record(reply, 1, sequence++, scenario == Case::GuestVersionTruncated ? 84 : 88, 0, 0, rejected);
        guest_entries = cursor;
        guest_records = sequence;
        put<uint32_t>(status, 16, cursor);
        put<uint32_t>(status, 32, 3);
    }

    void guest_extension()
    {
        assert(guest_records && get<uint32_t>(commands, 32) == guest_entries);
        assert(scenario != Case::GuestVersionRejected && scenario != Case::GuestVersionChanged &&
               scenario != Case::GuestVersionTruncated);
        const auto *request = commands + 4 * 4096;
        const uint32_t function = get<uint32_t>(request, 60);
        if (function != 64)
            fprintf(stderr, "GSP function %u sent before the required extended guest handshake\n", function);
        assert(function == 64 && get<uint32_t>(request, 36) == 3 && get<uint32_t>(request, 72) == 1);
        assert(get<uint32_t>(request, 56) == 300 && checksum(request, 348) == 0);
        const auto *params = request + 80;
        assert(!strcmp(reinterpret_cast<const char *>(params), "r570_00"));
        assert(get<uint32_t>(params, 256) == kTestSegment && get<uint16_t>(params, 260) == kTestBus &&
               get<uint16_t>(params, 262) == kTestSlot && get<uint32_t>(params, 264) == 0);

        uint32_t cursor = guest_entries, sequence = guest_records;
        if (scenario == Case::GuestExtensionStale || scenario == Case::GuestExtensionTimeout)
            status_record(status + (++cursor) * 4096, 64, sequence++, 80,
                          scenario == Case::GuestExtensionStale ? 0xbeef : 0, 42);
        if (scenario != Case::GuestExtensionTimeout)
            status_record(status + (++cursor) * 4096, 64, sequence++, 80,
                          scenario == Case::GuestExtensionRejected ? 0x5a : 0, 1);
        extension_entries = cursor;
        extension_records = sequence;
        put<uint32_t>(status, 16, cursor);
        put<uint32_t>(status, 32, 4);
    }

    void reply_to_rpc()
    {
        if (scenario == Case::RuntimeCpuSequence && get<uint32_t>(commands, 16) == 6)
        {
            assert(get<uint32_t>(commands, 32) == 4);
            const auto *request = commands + 6 * 4096;
            assert(get<uint32_t>(request, 60) == 76 && get<uint32_t>(request, 72) == 3 &&
                   get<uint32_t>(request, 80) == kRuntimeRpcInput);
            auto *stale = status + 5 * 4096;
            put<uint32_t>(stale, 80, 0xbeef);
            status_record(stale, 76, 4, 84, 0, 77);
            auto *event = status + 6 * 4096;
            const uint32_t script[]{8, 7, 0, 0, 0, 0, 0, 0, 0, 0,
                                    0, kTestReg, kTestSeed, 1, kTestReg, 0xff, 0xa2};
            memcpy(event + 80, script, sizeof(script));
            status_record(event, 0x1002, 5, 80 + sizeof(script), 0);
            put<uint32_t>(status, 16, 6);
            put<uint32_t>(status, 32, 6);
            return;
        }
        if (get<uint32_t>(commands, 16) == 3)
        {
            guest_info();
            return;
        }
        if (get<uint32_t>(commands, 16) == 4)
        {
            guest_extension();
            return;
        }
        assert(extension_records && get<uint32_t>(commands, 16) == 5 &&
               get<uint32_t>(commands, 32) == extension_entries);
        assert(scenario != Case::GuestExtensionRejected && scenario != Case::GuestExtensionTimeout);
        const auto *request = commands + 5 * 4096;
        assert(get<uint32_t>(request, 36) == 4 && get<uint32_t>(request, 60) == 65 && checksum(request, 1736) == 0);
        assert(get<uint32_t>(request, 72) == 2);
        uint32_t cursor = extension_entries, sequence = extension_records;
        if (scenario == Case::StaticInfoStale)
        {
            status_record(status + (++cursor) * 4096, 65, sequence++, 80, 0xbeef, 42);
            status_record(status + (++cursor) * 4096, 76, sequence++, 80, 0x1234, 41);
        }
        if (scenario == Case::CpuSequenceAfterInit)
            status_record(status + (++cursor) * 4096, 0x1002, sequence++, 80, 0);
        auto *reply = status + (++cursor) * 4096;
        if (scenario == Case::StaticInfoTruncated)
            status_record(reply, 65, sequence, 80, 0, 2);
        else
        {
            if (console_request())
            {
                const bool falcon_console = falcon_case >= FalconCase::Console;
                const uint64_t first = falcon_console && falcon_case != FalconCase::ConsoleRegionShifted ? 0 : 0x10000;
                const uint64_t end = first + console_request();
                put<uint32_t>(reply, 80 + 344, 2);
                put<uint64_t>(reply, 80 + 352, first);
                put<uint64_t>(reply, 80 + 360, scenario == Case::ConsoleTooSmall ? 0x1fffff : end - 1);
                put<uint64_t>(reply, 80 + 400, scenario == Case::ConsoleOverlap ? end - 0x1000 : end);
                put<uint64_t>(reply, 80 + 408, (uint64_t(board.vram_mib) << 20) - 1);
                if (falcon_console && falcon_case != FalconCase::ConsoleRegionNotScanout) reply[80 + 381] = 1;
            }
            put<uint32_t>(reply, 80 + 1204, 0x12345678);
            put<uint32_t>(reply, 80 + 1208, 0xabcdef01);
            put<uint32_t>(reply, 80 + 1212, 0x24681357);
            const uint32_t vram = board.vram_mib + (scenario == Case::StaticInfoBadVram ? 1 : 0);
            put<uint64_t>(reply, 80 + 1224, uint64_t(vram) << 20);
            put<uint32_t>(reply, 80 + 1600, 0xc1d00001);
            put<uint32_t>(reply, 80 + 1608, 0xc1d00003);
            status_record(reply, 65, sequence, 1736, 0, 2);
        }
        put<uint32_t>(status, 16, cursor);
        put<uint32_t>(status, 32, 5);
    }

    void falcon_booter(uint64_t metadata)
    {
        const uint64_t fb = uint64_t(board.vram_mib) << 20;
        const auto *wpr = address(metadata);
        assert(get<uint64_t>(wpr, 0) == 0xdc3aae21371a60b3ULL);
        assert(get<uint64_t>(wpr, 8) == 1 && get<uint64_t>(wpr, 24) == (turing() ? 0x1b8eea0U : 0x3d1c000U));
        assert(get<uint64_t>(wpr, 40) == (turing() ? 0x1000U : ampere() ? 0x6000U : 0x9000U));
        assert(get<uint64_t>(wpr, 48) == (turing() ? 0U : ampere() ? 0x1800U : 0x4800U));
        assert(get<uint64_t>(wpr, 56) == (turing() ? 0U : 0x800U) && get<uint64_t>(wpr, 64) == 0);
        assert(get<uint64_t>(wpr, 176) == fb && get<uint64_t>(wpr, 184) == fb - 0x20000);
        assert(get<uint64_t>(wpr, 168) == fb - 0x20000 && get<uint64_t>(wpr, 160) == 0x100000);
        assert(get<uint64_t>(wpr, 152) == fb - 0x120000 && wpr[241] == 1);
        assert(get<uint64_t>(wpr, 144) == fb - (turing() ? 0x121000U : ampere() ? 0x126000U : 0x129000U));
        assert(get<uint64_t>(wpr, 128) == ((turing() ? 106ULL : 128ULL) << 20));
        assert(get<uint64_t>(wpr, 88) == get<uint64_t>(wpr, 96) && get<uint64_t>(wpr, 104) == 0x100000);
        assert(fb - get<uint64_t>(wpr, 88) < (256ULL << 20));
        assert(wpr_low == ((get<uint64_t>(wpr, 152) >> 12) << 4));
        assert(wpr_high && gsp.bcr == (turing() ? 1U : 0x111U) && sec2.bcr == 1);
        assert(*address(get<uint64_t>(wpr, 32)) == 0xb8);
        assert(*address(get<uint64_t>(wpr, 72)) == 0xa7);
        const auto *root = address(get<uint64_t>(wpr, 16));
        const auto *mid = address(get<uint64_t>(root, 0));
        const auto *leaf = address(get<uint64_t>(mid, 0));
        assert(*address(get<uint64_t>(leaf, 0)) == 0xa7);
        if (turing())
        {
            assert(!get<uint64_t>(mid, 14 * 8));
            const auto *last_leaf = address(get<uint64_t>(mid, 13 * 8));
            constexpr uint32_t remainder = 0x1b8eea0 - 13 * 0x200000;
            constexpr uint32_t page = remainder / 4096;
            const uint64_t last = get<uint64_t>(last_leaf, page * 8);
            assert(last && !get<uint64_t>(last_leaf, (page + 1) * 8));
            assert(*address(last + remainder % 4096 - 1) == 0xa7);
            assert(*address(last + remainder % 4096) == 0);
        }
        const auto *args = check_libos(gsp.mailbox, turing());
        const uint64_t shared = get<uint64_t>(args, 0);
        assert(get<uint32_t>(args, 8) == 129 && args[48] == 1);
        assert(get<uint64_t>(args, 16) == 0x1000 && get<uint64_t>(args, 24) == 0x41000);
        commands = address(shared + 0x1000);
        status = address(shared + 0x41000);
        const auto *system = commands + 0x1000;
        assert(get<uint32_t>(commands, 16) == 2 && checksum(system, 1016) == 0);
        assert(get<uint32_t>(system, 56) == 968 && get<uint32_t>(system, 60) == 72);
        const uint32_t config_mirror = get<uint32_t>(system, 80 + 80);
        if (config_mirror != 0x88000)
            fprintf(stderr, "Expected PCI configuration mirror 0x88000 for device %04x, got 0x%x\n",
                    unsigned(board.pci_id), config_mirror);
        assert(config_mirror == 0x88000 && get<uint32_t>(system, 80 + 84) == 4096);
        assert(get<uint32_t>(system, 80 + 88) == pci_identity() && get<uint32_t>(system, 80 + 92) == 0x3ac81043);
        assert(system[80 + 840] == 0 && get<uint64_t>(system, 80 + 920) == 4096);
        assert(get<uint64_t>(system, 80 + 64) == console_request() && system[80 + 896] == bool(console_request()));
        assert(get<uint32_t>(commands + 0x2000, 60) == 73);
        if (falcon_case == FalconCase::Sec2Rejected)
        {
            sec2.mailbox = 7;
            return;
        }
        sec2.mailbox = 0;
        riscv_active = true;
        if (falcon_case != FalconCase::NoGspEvent)
            publish_gsp_ready();
    }

    void falcon_execute(FalconModel &falcon, bool secure)
    {
        assert(falcon.brom_algorithm == 1 && falcon.bcr == 1);
        if (secure)
        {
            assert(falcon.entry == 0x100 && falcon.imem_blocks == (ampere() ? 0x89U : 0x7dU));
            assert(falcon.dmem_blocks == (ampere() ? 0x62U : 0x60U));
            assert(falcon.brom_engine == 1 && falcon.brom_id == 3 && falcon.brom_signature == 0x10);
            assert(falcon.dmem.at(0x10) == 0x29 && falcon.dmem.at(0x18f) == 0x29);
            falcon_booter(falcon.mailbox);
            return;
        }
        assert(falcon.entry == 0x800 && falcon.imem_blocks == 1 && falcon.dmem_blocks == 8);
        assert(falcon.brom_engine == 0x20 && falcon.brom_id == 8 && falcon.brom_signature == 0x200);
        assert(falcon.dmem.at(0x200) == 0x63 && falcon.dmem.at(0x37f) == 0x63);
        finish_fwsec(falcon, falcon.dmem.data());
    }

    void turing_execute(FalconModel &falcon, bool secure)
    {
        assert(!falcon.brom_algorithm && falcon.bcr == 1);
        if (secure)
        {
            assert(!falcon.entry && falcon.imem_position == (board.model >= 116 ? 0x8400U : 0x8500U));
            assert(falcon.dmem.size() == 0x6200 && falcon.imem_secure);
            assert(falcon.dmem.at(0x1ff) == 0xa1 && falcon.dmem.at(0x210) == 0xa1);
            for (unsigned i = 0; i < 16; ++i) assert(falcon.dmem.at(0x200 + i) == (board.model >= 116 ? 0x39 : 0x29));
            falcon_booter(falcon.mailbox);
            return;
        }
        assert(falcon.entry == 0xfd00 && falcon.imem_position == 0x8000 && falcon.imem_blocks == 2);
        assert(!falcon.imem_secure && falcon.loader_translation && falcon.dmem.size() == 84);
        const auto *desc = falcon.dmem.data();
        for (unsigned i = 0; i < 8; ++i) assert(get<uint32_t>(desc, i * 4) == 0);
        assert(get<uint32_t>(desc, 32) == 4 && get<uint32_t>(desc, 44) == 0);
        assert(get<uint32_t>(desc, 48) == 0x100 && get<uint32_t>(desc, 52) == 0x100);
        assert(get<uint32_t>(desc, 56) == 0x300 && !get<uint32_t>(desc, 60));
        falcon.last_dma_read = get<uint64_t>(desc, 36);
        const auto *code = address(falcon.last_dma_read);
        assert(code[0] == 0x91 && code[0x37f] == 0x91 && code[0x380] == 0);
        assert(get<uint64_t>(desc, 64) == falcon.last_dma_read + 0x400 && get<uint32_t>(desc, 72) == 0x781);
        finish_fwsec(falcon, address(get<uint64_t>(desc, 64)));
    }

    void finish_fwsec(FalconModel &falcon, const uint8_t *dmem)
    {
        assert(get<uint32_t>(dmem, 0xac) == 0x15);
        const auto *cmd = dmem + 0x100;
        assert(get<uint32_t>(cmd, 0) == 1 && get<uint32_t>(cmd, 4) == 24 && !get<uint64_t>(cmd, 8));
        assert(get<uint32_t>(cmd, 20) == 2 && get<uint32_t>(cmd, 24) == 1 && get<uint32_t>(cmd, 28) == 20);
        assert(get<uint32_t>(cmd, 36) == 256 && get<uint32_t>(cmd, 40) == 2);
        const uint32_t pages = ((uint64_t(board.vram_mib) << 20) - 0x120000) >> 12;
        assert(get<uint32_t>(cmd, 32) == pages);
        if (falcon_case == FalconCase::FwsecTimeout)
        {
            falcon.cpu = 0x40;
            return;
        }
        frts_status = falcon_case == FalconCase::FrtsRejected ? 0x20000 : 0;
        wpr_low = (pages + (falcon_case == FalconCase::BadFrtsAddress)) << 4;
        wpr_high = (pages + 255) << 4;
    }

    uint32_t falcon_read(uint32_t offset)
    {
        if (offset >= 0x616330 && offset <= 0x619b30 && (offset - 0x616330) % 2048 == 0)
        {
            if (falcon_case == FalconCase::UnreadableHeads || offset >= 0x618330) return 0xbadf1300;
            const bool live = falcon_case == FalconCase::Active || (falcon_case >= FalconCase::Console &&
                              falcon_case != FalconCase::ConsoleNoHead);
            if (live && offset == 0x616330) return uint32_t(now / 16666666);
            if (live && falcon_case >= FalconCase::Console && offset == 0x616b30 &&
                !(riscv_active && falcon_case == FalconCase::ConsoleHeadStopped)) return uint32_t(now / 16666666);
            return 0;
        }
        switch (offset)
        {
        case 0: return board.boot42;
        case 0x118128: return 1;
        case 0x118234: return falcon_case == FalconCase::GfwBusy ? 1 : 0xff;
        case 0x1438: return frts_status;
        case 0x1704:
            assert(falcon_case >= FalconCase::Console);
            return falcon_case == FalconCase::ConsoleBar1Virtual || (riscv_active && falcon_case == FalconCase::ConsoleBar1Moved)
                       ? 0x80000000 : 0;
        case 0x1fa824: return wpr_low;
        case 0x1fa828: return wpr_high;
        case 0x625f04: return uint32_t((((uint64_t(board.vram_mib) << 20) - 0x20000) >> 16) << 8) | 8;
        case 0x111388: return riscv_active ? 0x80 : 0;
        case 0x111240: assert(turing()); return riscv_active ? 1 : 0;
        default: break;
        }
        const bool secure = offset >= 0x840000;
        const auto &falcon = secure ? sec2 : gsp;
        switch (offset - (secure ? 0x840000 : 0x110000))
        {
        case 0x3c0: return falcon.engine;
        case 0xf4: return 0x80000400 | (falcon_case == FalconCase::ResetStuck && falcon.resets == 2 ? 0x1000 : 0);
        case 0x1668: return falcon.bcr;
        case 0x100:
            if (!secure && sequence_core_step == 3)
                return now - sequence_began >= 1200000 ? 0x50 : 0x40;
            return falcon.cpu;
        case 0x40: return uint32_t(falcon.mailbox);
        case 0x108: assert(turing()); return secure ? 0xc0 : 0x80;
        case 0x10c: assert(turing()); return falcon_case == FalconCase::ResetStuck && falcon.resets == 2 ? 6 : 0;
        case 0x600: assert(!turing()); return 0;
        case 0x610: assert(turing() && !secure); return 0;
        case 0x624: return 0;
        case 0x118:
            return !secure && (falcon_case == FalconCase::UploadNotStarted ||
                               (falcon_case == FalconCase::UploadStuck && falcon.imem_blocks)) ? 1 : 2;
        default: assert(false && "unexpected Falcon register read"); return 0;
        }
    }

    void falcon_write(uint32_t offset, uint32_t value)
    {
        assert((config_command & 6) == 6);
        if (offset == 0x110c00)
        {
            assert(riscv_active && !value);
            reply_to_rpc();
            return;
        }
        if (offset == 0x110080)
        {
            assert(riscv_active && value == (turing() ? 0U : 0x8a51U));
            return;
        }
        const bool secure = offset >= 0x840000;
        auto &falcon = secure ? sec2 : gsp;
        switch (offset - (secure ? 0x840000 : 0x110000))
        {
        case 0x3c0:
            assert((falcon.engine ^ value) == 1);
            falcon.engine = value;
            if (!value) ++falcon.resets;
            break;
        case 0x1668:
            assert(!turing() && !secure);
            if (falcon_case == FalconCase::CpuSequence && falcon.resets == 3)
            {
                assert(!value);
                falcon.bcr = 1;
            }
            else
            {
                assert(falcon.resets == 2 && value == 0x111);
                falcon.bcr = value;
            }
            break;
        case 0x84: assert(value == board.boot42); break;
        case 0x624:
            assert(value == 0x80);
            if (!secure && falcon.resets == 3)
                assert(falcon_case == FalconCase::CpuSequence && sequence_core_step++ == 0);
            break;
        case 0x600: assert(!turing() && value == 5); break;
        case 0x610: assert(turing() && !secure && value == 5); falcon.loader_translation = true; break;
        case 0x10c:
            assert(!value);
            if (!secure && falcon.resets == 3)
                assert(falcon_case == FalconCase::CpuSequence && sequence_core_step++ == 1);
            break;
        case 0x180:
            assert(turing() && (value & 0x01000000) && !(value & ~0x1100ff00));
            falcon.imem_position = value & 0xffff;
            falcon.imem_secure = value & 0x10000000;
            assert(secure ? (falcon.imem_secure ? falcon.imem_position == 0x100 : !falcon.imem_position) :
                            (!falcon.imem_secure && falcon.imem_position == 0x7e00));
            break;
        case 0x184:
            assert(turing() && value == (secure ? 0xa1a1a1a1U : 0xccccccccU));
            falcon.imem_position += 4;
            break;
        case 0x188:
            assert(turing() && !(falcon.imem_position % 256));
            assert(value == falcon.imem_position / 256 + (secure ? 0 : 0x7f));
            ++falcon.imem_blocks;
            break;
        case 0x1c0: assert(turing() && value == 0x1000000 && falcon.dmem.empty()); break;
        case 0x1c4:
            assert(turing());
            falcon.dmem.resize(falcon.dmem.size() + 4);
            put<uint32_t>(falcon.dmem.data(), falcon.dmem.size() - 4, value);
            break;
        case 0x110: falcon.dma_base = uint64_t(value) << 8; break;
        case 0x128: assert(!value); break;
        case 0x114: falcon.destination = value; break;
        case 0x11c: falcon.offset = value; break;
        case 0x118:
        {
            falcon.last_dma_read = falcon.dma_base + falcon.offset;
            const auto *source = address(falcon.last_dma_read);
            assert(address(falcon.last_dma_read + 255) == source + 255);
            if (value == 0x614)
            {
                assert(falcon.destination == falcon.imem_blocks * 256);
                assert(falcon.offset == (secure ? 0x100 : 0x800) + falcon.destination);
                ++falcon.imem_blocks;
            }
            else
            {
                assert(value == 0x600 && falcon.destination == falcon.dmem_blocks * 256);
                assert(falcon.offset == falcon.destination);
                falcon.dmem.insert(falcon.dmem.end(), source, source + 256);
                ++falcon.dmem_blocks;
            }
            break;
        }
        case 0x1210: falcon.brom_signature = value; break;
        case 0x119c: falcon.brom_engine = value; break;
        case 0x1198: falcon.brom_id = value; break;
        case 0x1180: falcon.brom_algorithm = value; break;
        case 0x104: falcon.entry = value; break;
        case 0x40:
            falcon.mailbox = value;
            if (!secure) last_gsp_allocation = memory.at(turing() ? 14 : 31).physical;
            break;
        case 0x44: assert(!value); break;
        case 0x130:
            assert(value == 2);
            if (!secure && falcon.resets == 3)
            {
                assert(falcon_case == FalconCase::CpuSequence && sequence_core_step++ == 2);
                sequence_began = now;
            }
            else if (turing()) turing_execute(falcon, secure);
            else falcon_execute(falcon, secure);
            break;
        default: assert(false && "unexpected Falcon register write");
        }
    }

    static uint32_t read32(void *context, uint32_t offset)
    {
        auto &d = *static_cast<Device *>(context);
        assert(!(d.power_control & 3) && d.now >= d.config_ready);
        assert(d.config_command & 2);
        ++d.map_reads;
        if (offset == kTestReg || offset == kTestPollReg)
        {
            assert(d.sequence_writes);
            ++d.sequence_reads;
            return offset == kTestReg ? d.sequence_value : d.now - d.sequence_began >= 1200000;
        }
        if (offset == kTestEepromGrant)
        {
            assert(!d.rom.empty() && d.falcon_architecture == GspArchitecture::Ada);
            ++d.eeprom_reads;
            if (d.now >= d.eeprom_reply_ns)
            {
                assert(d.eeprom_status & kTestEepromRequest);
                d.eeprom_status = d.eeprom_reply;
                d.eeprom_reply_ns = UINT64_MAX;
            }
            return d.eeprom_status;
        }
        if (offset >= 0x300000 && offset < 0x400000 && !d.rom.empty())
        {
            ++d.rom_reads;
            if ((d.eeprom_status & (kTestEepromValid | kTestEepromAllow)) == kTestEepromValid)
                return UINT32_MAX;
            assert(!(offset & 3));
            const size_t byte = offset - 0x300000;
            return byte < d.rom.size() ? get<uint32_t>(d.rom.data(), byte) : UINT32_MAX;
        }
        if (offset >= 0x616320 && offset <= 0x619b20 && (offset - 0x616320) % 2048 == 0)
        {
            assert(d.console_request());
            const uint32_t head = (offset - 0x616320) / 2048;
            if (head == 0) return 0xffffffffU;
            if (head != 2 || d.scenario == Case::ConsoleInactive || (d.scenario == Case::ConsoleStopped && d.doorbell))
                return 0;
            if (d.scenario == Case::ConsoleReadFaultBefore || (d.scenario == Case::ConsoleReadFaultAfter && d.doorbell))
                return (d.now / 50'000'000) & 1 ? 0xbadf4103U : 0xbadf0038U;
            if (d.scenario == Case::ConsoleCounterReset)
                return d.now < 40'000'000 ? 67U : 0U;
            if (d.scenario == Case::ConsoleSlowCounter) return uint32_t(d.now / kSlowConsolePeriodNs);
            return uint32_t(d.now / 16'666'666);
        }
        if (d.falcon_case != FalconCase::Preflight && offset != 0xa00 && offset != 0x1183a4 && offset != 0x100ce0 &&
            offset != 0x824148 && offset != 0x8241dc)
            return d.falcon_read(offset);
        switch (offset)
        {
        case 0xa00: return d.board.boot42;
        case 0x1183a4: assert(!d.turing()); return d.board.vram_mib;
        case 0x100ce0:
            assert(d.turing() && d.board.vram_mib == 12288);
            return 0xca; // 12 MiB units, scaled by 2^10.
        case 0x824148: assert(!d.rom.empty()); return d.sec2_fuse;
        case 0x8241dc: assert(!d.rom.empty()); return d.fwsec_fuse;
        case 0x1fa828:
            if ((d.scenario == Case::FspPoweringUp && d.now < kFspStartupDelayNs) ||
                d.scenario == Case::FspWprUnreadable)
                return 0xbadf4103;
            if (d.scenario == Case::ActiveWpr ||
                (d.scenario == Case::FspStartsWithActiveWpr && d.now >= kFspStartupDelayNs))
                return 0x8000;
            return 0;
        case 0xad00bc:
            if (d.scenario == Case::FspPoweringUp || d.scenario == Case::FspStartsWithActiveWpr)
                return d.now < kFspStartupDelayNs ? 0 : 0xff;
            return d.scenario == Case::FspOffline || (d.scenario == Case::FspSlow && d.now < 4200000000ULL) ? 0 : 0xff;
        case 0x8f2c00: return 0;
        case 0x1100f4: return d.gsp_control();
        case 0x110040:
            assert(d.gsp_control() == 0x400 || d.gsp_control() == 0x2400);
            ++d.gsp_mailbox_reads;
            if (d.scenario == Case::GspFmcError) return 0x36;
            if (d.scenario == Case::GspAccessDelay && d.now - d.cot_sent_ns < 8000000)
                return uint32_t(d.fmc_arguments);
            return 0;
        case 0x110044:
            assert(d.scenario == Case::GspAccessDelay && d.now - d.cot_sent_ns < 8000000);
            ++d.gsp_args_reads;
            return uint32_t(d.fmc_arguments >> 32);
        case 0x111388:
            assert(d.gsp_os_writes == 1);
            ++d.gsp_cpu_reads;
            return d.scenario == Case::GspInactive ? 0x10 : 0x80;
        case 0x8f2c04: return d.fsp_tail;
        case 0x8f2c80: return 0;
        case 0x8f2c84: return d.scenario == Case::StaleMailbox ? 16 : d.reply_tail;
        case 0x8f2ac4:
            assert(d.emem_mode == (1U << 25) && d.reply_index < 5);
            return d.response[d.reply_index++];
        default:
            assert(false && "unexpected register read");
            return 0;
        }
    }

    static void write32(void *context, uint32_t offset, uint32_t value)
    {
        auto &d = *static_cast<Device *>(context);
        assert(!(d.power_control & 3) && d.now >= d.config_ready);
        ++d.map_writes;
        if (offset == kTestEepromGrant)
        {
            assert(d.falcon_architecture == GspArchitecture::Ada && (d.config_command & 2));
            assert((d.eeprom_status & (kTestEepromValid | kTestEepromRequest | kTestEepromAllow)) == kTestEepromValid);
            assert(value == (d.eeprom_status | kTestEepromRequest));
            ++d.eeprom_writes;
            d.eeprom_status = value;
            return;
        }
        if (offset == kTestReg)
        {
            if (!d.sequence_writes++) d.sequence_began = d.now;
            d.sequence_value = value;
            if (d.scenario == Case::RuntimeCpuSequence && value == kTestModified)
            {
                // Firmware sends the matching RPC acknowledgement only after
                // it observes the requested register operation.
                assert(d.sequence_writes == 2 && get<uint32_t>(d.commands, 32) == 6);
                auto *reply = d.status + 7 * 4096;
                put<uint32_t>(reply, 80, kRuntimeRpcOutput);
                status_record(reply, 76, 6, 84, 0, 3);
                put<uint32_t>(d.status, 16, 7);
            }
            return;
        }
        if (d.falcon_case != FalconCase::Preflight)
        {
            d.falcon_write(offset, value);
            return;
        }
        switch (offset)
        {
        case 0x8f2ac0: d.emem_mode = value; break;
        case 0x8f2ac4: assert(d.emem_mode == (1U << 24)); d.command.push_back(value); break;
        case 0x8f2c04: d.fsp_tail = value; break;
        case 0x8f2c00: assert(!value && !d.doorbell); d.doorbell = true; d.exchange(); break;
        case 0x8f2c84: assert(!value); d.reply_tail = value; break;
        case 0x8f2c80: assert(!value); break;
        case 0x110080:
            assert(d.gsp_control() == 0x400 && d.gsp_mailbox_reads && value == kBlackwellAppVersion);
            if (d.scenario == Case::GspAccessDelay) assert(d.now - d.cot_sent_ns >= 8000000 && d.gsp_args_reads);
            ++d.gsp_os_writes;
            break;
        case 0x110c00: assert(!value && d.gsp_os_writes == 1 && d.gsp_cpu_reads == 1); d.reply_to_rpc(); break;
        default: assert(false && "unexpected register write");
        }
    }
};

Device *device;

void restart_pci_binding()
{
    Device model(Case::Ready, {});
    device = &model;
    GpuPciDevice pci{};
    pci.vendor = 0x10de;
    pci.device = model.board.pci_id;
    pci.bars[0] = {0xa0000000, 0x1000000, 1};
    pci.bars[1] = {0x1c0000000ULL, 0x10000000, 1};
    pci.bars[3] = {0xd0000000, 0x2000000, 1};
    model.config_command |= (1U << 20) | 4;
    assert(check_active_pci_binding(pci).status == G2D_OK);
    model.config_command &= ~4U;
    assert(!strcmp(check_active_pci_binding(pci).stage, "restart-pci-command"));
    model.config_command |= 4;
    model.power_control = 3;
    assert(!strcmp(check_active_pci_binding(pci).stage, "restart-pci-power"));
    model.power_control = 0;
    model.config_bars[2] = 2;
    const auto moved = check_active_pci_binding(pci);
    assert(moved.status == G2D_UNSUPPORTED && moved.detail == 1 && !strcmp(moved.stage, "restart-pci-bar"));
    model.config_bars = kAssignedBars;
    model.scenario = Case::StalePci;
    assert(!strcmp(check_active_pci_binding(pci).stage, "restart-pci-command"));
    assert(!model.config_writes && !model.power_writes && !model.map_reads && !model.map_writes && !model.allocations);
}

void boot_test(Case scenario, const char *stage, G2DStatus status, bool published, bool decode = true,
               Board board = {})
{
    Device model(scenario, board);
    device = &model;
    GpuPciDevice pci{};
    pci.vendor = 0x10de;
    pci.device = board.pci_id;
    pci.segment = kTestSegment;
    pci.bus = kTestBus;
    pci.slot = kTestSlot;
    pci.function = kTestFunction;
    pci.revision = 0xa1;
    pci.bars[0] = {0xa0000000, 0x1000000, 1};
    pci.bars[1] = {0x1c0000000ULL, 0x10000000, 1};
    pci.bars[3] = {0xd0000000, 0x2000000, 1};
    if (!decode)
    {
        // The legacy PCI scanner can expose a descriptor for a BAR's high dword.
        pci.bars[2] = {0, 4096, 1};
        model.config_command = (model.config_command & ~2U) | 0x400U;
    }
    if (scenario == Case::PowerD2 || scenario == Case::BadPowerList) model.config_command |= 1U << 20;
    if (scenario == Case::PowerD2) model.power_control = 2;
    const uint32_t original = model.config_command;
    Files files;
    if (scenario == Case::ShortRead) files.gsp.fail_at = 1000000;
    GspSession session{};
    const BootResult result = boot_blackwell(pci, {&model, Device::read32, Device::write32, kBootBarBytes},
                                             files.view(), session,
                                             model.console_request());
    if (result.status != status || strcmp(result.stage, stage))
        fprintf(stderr, "Expected %s/%d, got %s/%d\n", stage, int(status), result.stage, int(result.status));
    assert(result.status == status && !strcmp(result.stage, stage));
    assert(result.published == published && model.doorbell == published);
    if (!strcmp(stage, "architecture"))
        assert(result.detail == board.boot42 && model.map_reads == 1 && !model.allocations);
    if (!strcmp(stage, "vram-size"))
        assert(result.detail == board.vram_mib && !model.allocations);
    if (model.console_request() && status == G2D_OK)
        assert(session.console_base == 0x10000 && session.console_bytes == model.console_request() && result.detail == 4);
    else
        assert(!session.console_base && !session.console_bytes);
    if (scenario == Case::ConsoleSlowCounter)
        assert(model.cot_sent_ns >= kSlowConsolePeriodNs && model.now >= 2 * kSlowConsolePeriodNs);
    if (scenario == Case::ConsoleReadFaultAfter) assert(result.detail == 4);
    if (published)
    {
        assert(model.config_writes == (decode ? 1U : 2U) && model.config_command == (original | 6U) &&
               model.memory.size() == 32);
        if (scenario == Case::Ready)
        {
            assert(get<uint32_t>(model.commands, 32) == 4 && result.vram_bytes == (uint64_t(board.vram_mib) << 20));
            assert(session.architecture == GspArchitecture::Blackwell && session.chip_model == board.model);
            assert(session.vram_bytes == result.vram_bytes && session.internal_client == 0xc1d00001 &&
                   session.internal_subdevice == 0xc1d00003);
            assert(result.engine_caps[0] == 0x12345678 && result.engine_caps[1] == 0xabcdef01 &&
                   result.engine_caps[2] == 0x24681357);
        }
        if (scenario == Case::GspAccessDelay)
            assert(model.gsp_os_writes == 1 && model.gsp_args_reads > 0 && model.guest_records);
        if (scenario >= Case::GspTargetMaskTimeout && scenario <= Case::GspInactive)
        {
            const bool os_written = scenario == Case::GspInactive;
            assert(model.gsp_os_writes == unsigned(os_written) && model.gsp_cpu_reads == unsigned(os_written));
            assert(!model.guest_records && get<uint32_t>(model.commands, 32) == 0);
            if (scenario == Case::GspTargetMaskTimeout) assert(result.detail == 0xbadf4103 && !model.gsp_mailbox_reads);
            if (scenario == Case::GspPrivilegeTimeout) assert(result.detail == 0x2400 && model.gsp_mailbox_reads > 1);
            if (scenario == Case::GspFmcError) assert(result.detail == 0x36 && model.gsp_mailbox_reads == 1);
            if (scenario == Case::GspInactive) assert(result.detail == 0x10);
        }
        if (scenario == Case::FspError) assert(result.detail == 0x1234);
        if (scenario == Case::CpuSequenceReady)
        {
            assert(session.boot_sequences == 1 && session.vram_bytes == uint64_t(board.vram_mib) << 20);
            assert(model.sequence_writes == 2 && model.sequence_reads >= 4 && model.sequence_value == kTestModified);
            assert(model.now - model.sequence_began >= 1200000 && model.init_entries == 3);
        }
        else if (scenario == Case::CpuSequencePoll)
            assert(result.detail == 0x1234 && model.sequence_writes == 1 && model.now - model.sequence_began == 250000);
        else if (scenario == Case::CpuSequenceDuringGuest)
            assert(session.boot_sequences == 1 && model.sequence_writes == 1 && model.sequence_value == kTestSeed);
        else
            assert(!session.boot_sequences && !model.sequence_writes && !model.sequence_reads);
        if (scenario == Case::StaticInfoStale)
            assert(session.internal_client == 0xc1d00001 && get<uint32_t>(model.commands, 32) == 6);
        if (scenario == Case::AdvisoryXidBeforeReady)
            assert(session.internal_client == 0xc1d00001 && get<uint32_t>(model.commands, 32) == 5);
        if (scenario == Case::GuestExtensionStale)
            assert(session.internal_client == 0xc1d00001 && get<uint32_t>(model.commands, 32) == 5);
        if (scenario == Case::GuestExtensionRejected || scenario == Case::GuestExtensionTimeout)
        {
            assert(get<uint32_t>(model.commands, 16) == 4 && get<uint32_t>(model.commands, 32) == 3);
            assert(!session.internal_client && !session.vram_bytes);
            assert(result.detail == (scenario == Case::GuestExtensionRejected ? 0x5a : 64));
        }
        if (scenario >= Case::GuestVersionRejected && scenario <= Case::GuestVersionTruncated)
        {
            assert(get<uint32_t>(model.commands, 16) == 3 && !session.internal_client && !session.vram_bytes);
            assert(result.detail == (scenario == Case::GuestVersionRejected ? 0x56 :
                                     scenario == Case::GuestVersionChanged ? 0x29000b : 4));
        }
        if (scenario == Case::RuntimeCpuSequence)
        {
            uint32_t value = kRuntimeRpcInput, received = 0;
            const BootRegisters io{&model, Device::read32, Device::write32, kBootBarBytes};
            const auto rpc = gsp_request(session, io, 76, "runtime-sequence-control", &value, sizeof(value), received);
            if (rpc.status != G2D_OK)
                fprintf(stderr, "Expected runtime GSP sequence completion, got %s/%d\n", rpc.stage, int(rpc.status));
            assert(rpc.status == G2D_OK && rpc.rpc_acknowledged && received == sizeof(value) &&
                   value == kRuntimeRpcOutput && model.sequence_writes == 2 && model.sequence_value == kTestModified);
            assert(session.can_submit() && !session.boot_sequences && get<uint32_t>(model.commands, 32) == 7);
        }
        // Simulate a powered-off device at the end of this host test.
        for (const auto &chunk : model.memory)
            free(chunk.data);
    }
    else
    {
        assert(model.memory.empty() && !model.map_writes && model.config_command == original);
        const bool refused = !strcmp(stage, "pci-id") || scenario == Case::StalePci ||
                             scenario == Case::StaleBar || scenario == Case::PowerD2 ||
                             scenario == Case::BadPowerList || (!decode && model.console_request());
        const uint32_t expected_writes = refused ? 0 : decode ? (scenario == Case::StaleMailbox ? 2U : 0U)
                                                              : (scenario == Case::StaleMailbox ? 3U : 2U);
        assert(model.config_writes == expected_writes);
        if (refused || scenario == Case::DecodeIgnored) assert(!model.map_reads && !model.allocations);
    }
}

void blackwell_power_test(Case scenario, PowerBehavior behavior, const char *stage, G2DStatus status,
                          uint32_t expected_pm_writes, bool asleep, bool published, bool decode = true)
{
    Device model(scenario, {});
    device = &model;
    const bool drop_bar = behavior == PowerBehavior::IgnoreBarRestore;
    const bool reset = behavior == PowerBehavior::ResetConfig || drop_bar;
    model.power_behavior = behavior;
    const uint32_t sleeping = reset ? kSleepingControl & ~8U : kSleepingControl;
    model.power_control = sleeping;
    model.config_command |= (1U << 20) | 4;
    if (reset) model.config_command |= 0x401;
    if (!decode) model.config_command &= ~2U;
    const uint32_t original = model.config_command;
    GpuPciDevice pci{};
    pci.vendor = 0x10de;
    pci.device = model.board.pci_id;
    pci.segment = kTestSegment;
    pci.bus = kTestBus;
    pci.slot = kTestSlot;
    pci.function = kTestFunction;
    pci.revision = 0xa1;
    pci.bars[0] = {0xa0000000, 0x1000000, 1};
    pci.bars[1] = {0x1c0000000ULL, 0x10000000, 1};
    pci.bars[3] = {0xd0000000, 0x2000000, 1};

    Files files;
    if (scenario == Case::ShortRead) files.gsp.fail_at = 1000000;
    GspSession session{};
    const BootResult result = boot_blackwell(pci, {&model, Device::read32, Device::write32}, files.view(), session,
                                             model.console_request());
    if (result.status != status || strcmp(result.stage, stage))
        fprintf(stderr, "Expected %s/%d, got %s/%d (detail %x)\n", stage, int(status), result.stage, int(result.status),
                result.detail);
    assert(result.status == status && !strcmp(result.stage, stage));
    assert(model.power_writes == expected_pm_writes);
    assert(model.power_control == (asleep ? sleeping : sleeping & ~3U));
    assert(result.published == published && model.doorbell == published);
    if (published)
    {
        assert(model.config_command == (original | 6U) && model.memory.size() == 32);
        assert(session.pci_woke_d3hot && session.pci_restored_bars == reset);
    }
    else
    {
        assert(model.memory.empty() && !model.map_writes);
        if (drop_bar) assert(model.config_command == (original & ~7U));
        else if (asleep) assert(model.config_command == original);
        else assert(model.config_command == (original & ~4U));
        if ((behavior != PowerBehavior::Normal && behavior != PowerBehavior::IgnoreSleep && !reset) ||
            drop_bar || (reset && !expected_pm_writes))
            assert(!model.map_reads && !model.allocations);
        if (scenario == Case::Console) assert(!model.config_writes && !model.map_reads && !model.allocations);
    }
    if (reset && expected_pm_writes && !drop_bar)
        assert(model.config_bars == kAssignedBars && model.bar_writes == 4);
    if (!reset || !expected_pm_writes) assert(!model.bar_writes);
    if (drop_bar) assert(result.detail == 2 && model.config_bars[2] == 0);
    if (scenario == Case::FspPoweringUp)
        assert(model.cot_sent_ns >= kFspStartupDelayNs && session.vram_bytes == (uint64_t(model.board.vram_mib) << 20));
    if (scenario == Case::FspStartsWithActiveWpr)
        assert(result.detail == 0x8000 && !model.allocations && !session.vram_bytes);
    if (scenario == Case::FspWprUnreadable)
        assert(result.detail == 0xbadf4103 && !model.allocations && !session.vram_bytes);
    for (const auto &chunk : model.memory) free(chunk.data);
}

void falcon_probe_test(GspArchitecture architecture)
{
    const bool ampere = architecture == GspArchitecture::Ampere;
    const Board board = ampere ? Board{0x2503, 0x176000a1, 12288, 106} : Board{0x2786, 0x194000a1, 12288, 104};
    Device model(Case::Ready, board);
    device = &model;
    model.falcon_architecture = architecture;
    model.rom = falcon_rom(true).header;
    model.config_command &= ~2U;
    const uint32_t original = model.config_command;
    GpuPciDevice pci{};
    pci.vendor = 0x10de;
    pci.device = model.board.pci_id;
    pci.bars[0] = {0xa0000000, 0x1000000, 1};

    FalconFiles files(architecture);
    FalconBootInputs inputs{};
    const BootRegisters registers{&model, Device::read32, Device::write32};
    BootResult result = boot_falcon(pci, registers, files.view(), architecture, inputs);
    assert(!strcmp(result.stage, "falcon-boot-inputs") && result.status == G2D_OK && !result.published);
    assert(result.detail == model.board.boot42 && inputs.vbios.fwsec.image.bytes == 0x900);
    assert(inputs.fwsec_version == 2 && inputs.sec2_version == 1);
    assert(inputs.fwsec_signature.offset == inputs.vbios.fwsec.signatures.offset + kFalconSignatureBytes);
    assert(inputs.sec2_signature.offset == inputs.firmware.booter.signatures.offset);
    assert(model.config_writes == 2 && model.config_command == original && !model.map_writes && !model.allocations);

    model.fwsec_fuse = model.sec2_fuse = 0;
    result = boot_falcon(pci, registers, files.view(), architecture, inputs);
    assert(result.status == G2D_OK && inputs.fwsec_version == 0 && inputs.sec2_version == 0);
    assert(inputs.fwsec_signature.offset == inputs.vbios.fwsec.signatures.offset);
    assert(inputs.sec2_signature.offset == inputs.firmware.booter.signatures.offset + kFalconSignatureBytes);

    model.map_reads = 0;
    model.board.boot42 = ampere ? 0x194000a1 : 0x174000a1;
    result = boot_falcon(pci, registers, files.view(), architecture, inputs);
    assert(!strcmp(result.stage, "falcon-architecture") && result.status == G2D_UNSUPPORTED);
    assert(model.map_reads == 1 && !inputs.firmware.gsp.image.bytes);
    assert(model.config_writes == 6 && model.config_command == original && !model.map_writes && !model.allocations);

    model.board.boot42 = board.boot42;
    model.fwsec_fuse = 1;
    result = boot_falcon(pci, registers, files.view(), architecture, inputs);
    assert(!strcmp(result.stage, "falcon-fwsec-signature") && result.status == G2D_UNSUPPORTED && result.detail == 1);
    assert(!inputs.fwsec_signature.bytes && !inputs.sec2_signature.bytes);
    model.fwsec_fuse = 0;
    model.sec2_fuse = 2;
    result = boot_falcon(pci, registers, files.view(), architecture, inputs);
    assert(!strcmp(result.stage, "falcon-sec2-signature") && result.status == G2D_UNSUPPORTED && result.detail == 2);
    assert(model.config_writes == 10 && model.config_command == original && !model.map_writes && !model.allocations);

    model.map_reads = 0;
    model.scenario = Case::StalePci;
    result = boot_falcon(pci, registers, files.view(), architecture, inputs);
    assert(!strcmp(result.stage, "falcon-pci-config") && result.status == G2D_UNSUPPORTED);
    assert(model.config_writes == 10 && !model.map_reads);
    model.scenario = Case::Ready;
    model.config_command |= 1U << 20;
    model.power_control = kSleepingControl;
    result = boot_falcon(pci, registers, files.view(), architecture, inputs);
    assert(!strcmp(result.stage, "falcon-pci-power") && result.status == G2D_UNSUPPORTED);
    assert(!model.power_writes && model.config_writes == 10 && !model.map_reads);
    assert(!supports_ada_pci(0x8086, 0x2786) && !supports_ada_pci(0x10de, 0x2d59));
    assert(!supports_ampere_pci(0x8086, 0x2503) && !supports_ampere_pci(0x10de, 0x2822));
    for (const uint16_t id : {0x2204, 0x2420, 0x2484, 0x2503, 0x25a2})
        assert(supports_ampere_pci(0x10de, id));
}

enum class InitialPower { Awake, D3hot, D3hotReset };

void falcon_boot_test(GspArchitecture architecture, FalconCase scenario, const char *stage,
                       G2DStatus status, size_t retained, bool tu11x = false,
                       InitialPower initial_power = InitialPower::Awake)
{
    const bool ampere = architecture == GspArchitecture::Ampere;
    const bool turing = architecture == GspArchitecture::Turing;
    const Board board = turing ? (tu11x ? Board{0x1f82, 0x167000a1, 12288, 117} : Board{0x1e04, 0x162000a1, 12288, 102}) :
                        ampere ? Board{0x2503, 0x176000a1, 12288, 106} : Board{0x2786, 0x194000a1, 12288, 104};
    Device model(Case::Ready, board);
    device = &model;
    model.rom = falcon_rom(true, turing).header;
    model.falcon_case = scenario;
    model.falcon_architecture = architecture;
    const bool from_d3hot = initial_power != InitialPower::Awake;
    const bool reset = initial_power == InitialPower::D3hotReset;
    if (!model.console_request() || scenario == FalconCase::ConsoleNoDecode) model.config_command &= ~2U;
    if (from_d3hot)
    {
        model.config_command |= (1U << 20) | 4;
        model.power_control = reset ? kSleepingControl & ~8U : kSleepingControl;
    }
    const uint32_t original = model.config_command;
    GpuPciDevice pci{};
    pci.vendor = 0x10de;
    pci.device = model.board.pci_id;
    pci.segment = kTestSegment;
    pci.bus = kTestBus;
    pci.slot = kTestSlot;
    pci.function = kTestFunction;
    pci.revision = 0xa1;
    pci.bars[0] = {0xa0000000, 0x1000000, 1};
    pci.bars[1] = {0x1c0000000ULL, 0x10000000, 1};
    pci.bars[3] = {0xd0000000, 0x2000000, 1};

    FalconFiles files(architecture);
    TuringFiles turing_files;
    FalconBootInputs inputs{};
    GspSession session{};
    const BootResult result = boot_falcon(pci, {&model, Device::read32, Device::write32, kFalconBootBarBytes},
                                          turing ? turing_files.view() : files.view(), architecture, inputs,
                                          &session, model.console_request());
    if (result.status != status || strcmp(result.stage, stage))
        fprintf(stderr, "Expected %s/%d, got %s/%d (detail %x)\n", stage, int(status), result.stage, int(result.status),
                result.detail);
    assert(result.status == status && !strcmp(result.stage, stage));
    assert(result.published == bool(retained) && model.memory.size() == retained);
    assert(model.config_command == (retained ? original | 6U : original));
    if (status == G2D_OK)
    {
        const bool legacy_core = scenario == FalconCase::CpuSequence;
        assert(model.riscv_active && model.gsp.resets == (legacy_core ? 3U : 2U) && model.sec2.resets == 1);
        assert(session.boot_sequences == (legacy_core ? 1U : 0U));
        assert(session.architecture == architecture && session.chip_model == model.board.model);
        assert(session.vram_bytes == (12ULL << 30));
        assert(session.internal_client == 0xc1d00001 && session.internal_subdevice == 0xc1d00003);
        assert(result.engine_caps[0] == 0x12345678 && result.engine_caps[1] == 0xabcdef01 &&
               result.engine_caps[2] == 0x24681357);
        assert(!session.console_base && session.console_bytes == model.console_request());
        if (model.console_request()) assert(result.detail == 3);
    }
    else
    {
        assert(!session.vram_bytes && !session.internal_client);
    }
    if (from_d3hot)
    {
        assert(model.power_writes == (retained ? 1U : 2U));
        assert((model.power_control & 3) == (retained ? 0U : 3U));
        assert(session.pci_woke_d3hot == (status == G2D_OK));
        assert(session.pci_restored_bars == (reset && status == G2D_OK));
    }
    assert(model.config_bars == kAssignedBars && model.bar_writes == (reset ? 4U : 0U));
    if (scenario == FalconCase::Active || scenario == FalconCase::UnreadableHeads || scenario == FalconCase::GfwBusy)
        assert(!model.map_writes && !model.allocations);
    if (model.console_request() && !retained)
        assert(!model.config_writes && !model.map_writes && !model.allocations);
    if (retained == 1)
        assert(!model.last_gsp_allocation && model.memory[0].physical <= model.gsp.last_dma_read &&
               model.gsp.last_dma_read - model.memory[0].physical < model.memory[0].bytes);
    // The harness ends with the device powered off.
    for (const auto &chunk : model.memory)
        free(chunk.data);
}

void ada_eeprom_test()
{
    constexpr auto architecture = GspArchitecture::Ada;
    constexpr Board board{0x2786, 0x194000a1, 12288, 104};
    constexpr uint32_t waiting = kTestEepromValid | (1U << 8); // Preserve unrelated scratch bits.
    constexpr uint32_t requested = waiting | kTestEepromRequest;
    constexpr uint32_t granted = requested | kTestEepromAllow;
    constexpr uint32_t lost = 0xbadf0038;
    constexpr const char *grant_stage = "falcon-vbios-eeprom-grant";
    const struct
    {
        uint32_t initial, reply, writes;
        bool input_only;
        const char *stage;
        G2DStatus status;
        bool wpr_active = false;
    } cases[] = {
        {waiting, waiting, 0, true, grant_stage, G2D_BUSY},
        {granted, granted, 0, true, "falcon-boot-inputs", G2D_OK},
        {UINT32_MAX, UINT32_MAX, 0, true, grant_stage, G2D_DEVICE_LOST},
        {waiting, waiting, 0, false, "falcon-wpr-active", G2D_BUSY, true},
        {waiting, granted, 1, false, "gsp-static-info", G2D_OK},
        {requested, granted, 0, false, "gsp-static-info", G2D_OK},
        {waiting, waiting, 1, false, grant_stage, G2D_TIMED_OUT},
        {waiting, lost, 1, false, grant_stage, G2D_DEVICE_LOST},
    };
    FalconFiles files;
    for (const auto &test : cases)
    {
        Device model(Case::Ready, board);
        device = &model;
        model.rom = falcon_rom(true).header;
        model.config_command &= ~2U;
        const uint32_t original = model.config_command;
        model.falcon_case = test.input_only ? FalconCase::Preflight : FalconCase::Ready;
        if (test.wpr_active) model.wpr_high = 0x8000;
        model.eeprom_status = test.initial;
        model.eeprom_reply = test.reply;
        if (test.reply != test.initial) model.eeprom_reply_ns = 3000000;

        GpuPciDevice pci{};
        pci.vendor = 0x10de;
        pci.device = board.pci_id;
        pci.segment = kTestSegment;
        pci.bus = kTestBus;
        pci.slot = kTestSlot;
        pci.function = kTestFunction;
        pci.revision = 0xa1;
        pci.bars[0] = {0xa0000000, 0x1000000, 1};
        pci.bars[1] = {0x1c0000000ULL, 0x10000000, 1};
        pci.bars[3] = {0xd0000000, 0x2000000, 1};
        FalconBootInputs inputs{};
        GspSession session{};
        const BootResult result = boot_falcon(pci, {&model, Device::read32, Device::write32, kFalconBootBarBytes},
                                              files.view(), architecture, inputs, test.input_only ? nullptr : &session);
        if (result.status != test.status || strcmp(result.stage, test.stage))
            fprintf(stderr, "EEPROM 0x%x: expected %s/%d, got %s/%d\n", test.initial, test.stage, int(test.status),
                    result.stage, int(result.status));
        assert(result.status == test.status && !strcmp(result.stage, test.stage));
        assert(model.eeprom_reads && model.eeprom_writes == test.writes);
        const bool passed = test.status == G2D_OK;
        const bool booted = passed && !test.input_only;
        assert(bool(model.rom_reads) == passed && bool(inputs.vbios.fwsec.image.bytes) == passed);
        assert(result.published == booted && model.memory.size() == (booted ? 32U : 0U));
        assert(model.config_command == (booted ? original | 6U : original));
        if (booted) assert(model.riscv_active && session.vram_bytes == (12ULL << 30));
        else assert(model.map_writes == test.writes && !model.allocations);
        if (test.status == G2D_TIMED_OUT)
            assert(model.now >= 5000000000ULL && model.now < 5001000000ULL && result.detail == requested);
        if (test.status == G2D_DEVICE_LOST) assert(result.detail == test.reply);
        for (const auto &chunk : model.memory)
            free(chunk.data);
    }
}

void turing_firmware_test()
{
    constexpr auto architecture = GspArchitecture::Turing;
    for (uint16_t id : {0x1e02, 0x1e04, 0x1f15, 0x1f82, 0x2182, 0x21c4})
        assert(supports_turing_pci(0x10de, id) && !supports_ampere_pci(0x10de, id));
    assert(!supports_turing_pci(0x8086, 0x2182) && !supports_turing_pci(0x10de, 0x25a7));
    TuringFiles files;
    FalconBootLayout layout{};
    for (bool tu11x : {false, true})
    {
        assert(!parse_falcon_firmware(files.view(), architecture, layout, tu11x));
        assert(layout.gsp.image_signature.offset == (tu11x ? 8192 : 4096) + 0x1b8eea0U);
        assert(layout.booter.nonsecure_code.bytes == 256 && layout.booter.code_offset == 256);
        assert(layout.booter.code_bytes == (tu11x ? 0x8300U : 0x8400U));
    }
    auto missing = files.view();
    missing.alternate_booter = {};
    assert(!parse_falcon_firmware(missing, architecture, layout));
    assert(parse_falcon_firmware(missing, architecture, layout, true) == kTu11xBooterFile);
    missing.generic_loader = {};
    assert(parse_falcon_firmware(missing, architecture, layout) == kTuringLoaderFile);

    for (bool extended : {false, true})
    {
        auto rom = falcon_rom(extended, true);
        FalconVbiosLayout bios{};
        assert(parse_falcon_vbios(rom.view(), bios, true) && !bios.signature_versions);
        assert(bios.legacy_code_bytes == 0x380 && bios.fwsec.code_offset == 0x100 && bios.fwsec.code_bytes == 0x300);
        assert(bios.fwsec.data_offset == 0x394 && bios.command_offset == 0x100 && bios.command_selector_offset == 0xac);
        assert(!parse_falcon_vbios(rom.view(), bios));
        const uint32_t descriptor = extended ? 0x2b00 : 0x900;
        put<uint32_t>(rom.header.data() + descriptor, 48, 0xffffffffU);
        assert(!parse_falcon_vbios(rom.view(), bios, true));
    }
}
} // namespace

extern "C" void *__real_memcpy(void *output, const void *input, size_t bytes);
extern "C" void *__wrap_memcpy(void *output, const void *input, size_t bytes)
{
    if (status_word_to_update && input == status_word_to_update && bytes >= sizeof(uint32_t))
    {
        const uint32_t delivered = 0x24681357;
        __real_memcpy(status_word_to_update, &delivered, sizeof(delivered));
        status_word_to_update = nullptr;
    }
    return __real_memcpy(output, input, bytes);
}

extern "C" uint64_t gpu_now_ns() { return device->now; }
extern "C" void gpu_sleep_ns(uint64_t ns)
{
    if (auto *record = delayed_queue_record)
    {
        assert(get<uint32_t>(record->commands, 32) == 62);
        if (++record->waits == 1)
            put<uint32_t>(record->status, 16, 1);
        else
        {
            assert(record->waits == 2);
            memcpy(record->status + 4096, record->tail, record->tail_bytes);
            delayed_queue_record = nullptr;
        }
        return;
    }
    if (!device) return;
    // A scheduler wake can be early. PCI access still has to respect the
    // whole recovery window after a change to PMCSR.
    if (device->now < device->config_ready && ns > 1000000) ns = 1000000;
    device->now += ns;
}

extern "C" uint32_t gpu_pci_read32(const GpuPciDevice *, uint32_t offset)
{
    assert(device->now >= device->config_ready);
    if (device->power_behavior == PowerBehavior::LoseIdentity && device->power_writes) return 0xffffffffU;
    if (offset >= 0x10 && offset <= 0x24)
    {
        if (offset == 0x18 && (device->scenario == Case::StaleBar ||
            (device->power_behavior == PowerBehavior::MoveBar && !(device->power_control & 3))))
            return 2;
        return device->config_bars[(offset - 0x10) / 4];
    }
    switch (offset)
    {
    case 0: return device->scenario == Case::StalePci ? 0x2d0510de : device->pci_identity();
    case 4: return device->config_command;
    case 0x2c: return 0x3ac81043;
    case 0x34: return 0x50;
    case 0x50: return device->scenario == Case::BadPowerList ? 0x5010 : 0x00030001;
    case 0x54: return device->power_control;
    default: assert(false); return 0;
    }
}

extern "C" void gpu_pci_write32(const GpuPciDevice *, uint32_t offset, uint32_t value)
{
    assert(device->now >= device->config_ready);
    assert(device->power_behavior != PowerBehavior::LoseIdentity || !device->power_writes);
    if (offset == 0x54)
    {
        assert(!(device->config_command & 4));
        assert((value & ~3U) == (device->power_control & ~(0x8000U | 3U)));
        const uint32_t state = value & 3U;
        assert(state == 0 || state == 3);
        const auto behavior = device->power_behavior;
        if (!state && !(device->power_control & 8))
        {
            assert(!(device->config_command & 7));
            device->config_command &= 0xffff0000;
            device->config_bars = {0, 0xc, 0, 0, 0, 0};
        }
        if (behavior != (state ? PowerBehavior::IgnoreSleep : PowerBehavior::IgnoreWake))
            device->power_control = (device->power_control & ~3U) | state;
        ++device->power_writes;
        device->config_ready = device->now + 10000000;
        return;
    }
    if (offset >= 0x10 && offset <= 0x24)
    {
        assert(!(device->config_command & 7) && !(device->power_control & 3));
        const uint32_t index = (offset - 0x10) / 4;
        assert(value == kAssignedBars[index]);
        if (device->power_behavior != PowerBehavior::IgnoreBarRestore || index != 2)
            device->config_bars[index] = value;
        ++device->bar_writes;
        return;
    }
    assert(offset == 4 && value <= 0xffff);
    if (!(device->power_control & 3) && (value & 7)) assert(device->config_bars == kAssignedBars);
    if (device->scenario == Case::DecodeIgnored) value &= ~2U;
    if (device->power_behavior == PowerBehavior::IgnoreMasterDisable) value |= 4U;
    device->config_command = (device->config_command & 0xffff0000) | value;
    ++device->config_writes;
}

extern "C" G2DStatus gpu_dma_allocate(uint64_t bytes, GpuDmaBuffer *output)
{
    if (++device->allocations == 3 && device->scenario == Case::DmaFailure) return G2D_NO_MEMORY;
    assert(bytes);
    const size_t rounded = (bytes + 4095) & ~size_t(4095);
    void *data = aligned_alloc(4096, rounded);
    assert(data);
    memset(data, 0, rounded);
    *output = {device->next_physical, rounded, data};
    device->memory.push_back(*output);
    device->next_physical += rounded + 4096; // Exercise noncontiguous image chunks.
    return G2D_OK;
}

extern "C" void gpu_dma_release(GpuDmaBuffer *buffer)
{
    if (!buffer->data) return;
    assert(!device->doorbell);
    assert(!device->last_gsp_allocation || buffer->physical > device->last_gsp_allocation);
    auto &owned = device->memory;
    const auto it = std::find_if(owned.begin(), owned.end(), [&](const GpuDmaBuffer &chunk) {
        return chunk.physical == buffer->physical;
    });
    assert(it != owned.end() && it->data == buffer->data);
    free(buffer->data);
    owned.erase(it);
    *buffer = {};
}

int main(int argc, char **argv)
{
    assert(argc >= 2);
    const std::string scenario = argv[1];
    const auto falcon_architecture = scenario.rfind("turing-", 0) == 0 ? GspArchitecture::Turing :
                                     scenario.rfind("ampere-", 0) == 0 ? GspArchitecture::Ampere : GspArchitecture::Ada;
    const auto check_boot = [&](FalconCase test, const char *stage, G2DStatus status, size_t retained) {
        falcon_boot_test(falcon_architecture, test, stage, status, retained);
    };
    if (scenario == "firmware") firmware_test();
    else if (scenario == "restart-pci-binding") restart_pci_binding();
    else if (scenario == "ada-firmware") ada_firmware_test();
    else if (scenario == "ada-eeprom") ada_eeprom_test();
    else if (scenario == "turing-firmware") turing_firmware_test();
    else if (scenario == "ada-probe" || scenario == "ampere-probe") falcon_probe_test(falcon_architecture);
    else if (scenario == "ada-boot" || scenario == "ampere-boot")
    {
        check_boot(FalconCase::Ready, "gsp-static-info", G2D_OK, 32);
        falcon_boot_test(falcon_architecture, FalconCase::Ready, "gsp-static-info", G2D_OK, 32, false, InitialPower::D3hot);
        falcon_boot_test(falcon_architecture, FalconCase::Ready, "gsp-static-info", G2D_OK, 32, false,
                         InitialPower::D3hotReset);
        falcon_boot_test(falcon_architecture, FalconCase::GfwBusy, "falcon-gfw-ready", G2D_TIMED_OUT, 0, false,
                         InitialPower::D3hotReset);
        falcon_boot_test(falcon_architecture, FalconCase::FwsecTimeout, "falcon-fwsec-execute", G2D_TIMED_OUT, 1, false,
                         InitialPower::D3hot);
        check_boot(FalconCase::Active, "falcon-active-scanout", G2D_BUSY, 0);
        check_boot(FalconCase::UnreadableHeads, "falcon-scanout-read", G2D_DEVICE_LOST, 0);
        check_boot(FalconCase::GfwBusy, "falcon-gfw-ready", G2D_TIMED_OUT, 0);
        check_boot(FalconCase::UploadNotStarted, "falcon-fwsec-dma", G2D_TIMED_OUT, 0);
        check_boot(FalconCase::UploadStuck, "falcon-fwsec-dma", G2D_TIMED_OUT, 1);
        check_boot(FalconCase::FwsecTimeout, "falcon-fwsec-execute", G2D_TIMED_OUT, 1);
        check_boot(FalconCase::FrtsRejected, "falcon-frts-status", G2D_DEVICE_LOST, 1);
        check_boot(FalconCase::BadFrtsAddress, "falcon-frts-region", G2D_DEVICE_LOST, 1);
        check_boot(FalconCase::ResetStuck, "falcon-gsp-riscv-reset", G2D_TIMED_OUT, 0);
        check_boot(FalconCase::Sec2Rejected, "falcon-sec2-execute", G2D_DEVICE_LOST, 33);
        check_boot(FalconCase::NoGspEvent, "gsp-init-done", G2D_TIMED_OUT, 33);
    }
    else if (scenario == "ada-console" || scenario == "ampere-console")
    {
        check_boot(FalconCase::Console, "gsp-static-info", G2D_OK, 32);
        check_boot(FalconCase::ConsoleInvalidSize, "falcon-console-size", G2D_UNSUPPORTED, 0);
        check_boot(FalconCase::ConsoleNoDecode, "falcon-console-decode", G2D_UNSUPPORTED, 0);
        check_boot(FalconCase::ConsoleNoHead, "scanout-head-before", G2D_UNSUPPORTED, 0);
        check_boot(FalconCase::ConsoleBar1Virtual, "falcon-console-bar1-before", G2D_UNSUPPORTED, 0);
        check_boot(FalconCase::ConsoleBar1Moved, "falcon-console-bar1-after", G2D_DEVICE_LOST, 33);
        check_boot(FalconCase::ConsoleRegionShifted, "gsp-console-region", G2D_UNSUPPORTED, 33);
        check_boot(FalconCase::ConsoleRegionNotScanout, "gsp-console-region", G2D_UNSUPPORTED, 33);
        check_boot(FalconCase::ConsoleHeadStopped, "scanout-head-after", G2D_DEVICE_LOST, 33);
    }
    else if (scenario == "turing-boot")
    {
        check_boot(FalconCase::Ready, "gsp-static-info", G2D_OK, 15);
        falcon_boot_test(falcon_architecture, FalconCase::Ready, "gsp-static-info", G2D_OK, 15, false, InitialPower::D3hot);
        falcon_boot_test(falcon_architecture, FalconCase::Ready, "gsp-static-info", G2D_OK, 15, false,
                         InitialPower::D3hotReset);
        falcon_boot_test(falcon_architecture, FalconCase::Console, "gsp-static-info", G2D_OK, 15, true);
        check_boot(FalconCase::ConsoleBar1Virtual, "falcon-console-bar1-before", G2D_UNSUPPORTED, 0);
        check_boot(FalconCase::FwsecTimeout, "turing-fwsec-execute", G2D_TIMED_OUT, 1);
        check_boot(FalconCase::FrtsRejected, "falcon-frts-status", G2D_DEVICE_LOST, 1);
        check_boot(FalconCase::ResetStuck, "falcon-gsp-riscv-reset", G2D_TIMED_OUT, 0);
        check_boot(FalconCase::Sec2Rejected, "turing-sec2-execute", G2D_DEVICE_LOST, 16);
        check_boot(FalconCase::NoGspEvent, "gsp-init-done", G2D_TIMED_OUT, 16);
        check_boot(FalconCase::ConsoleHeadStopped, "scanout-head-after", G2D_DEVICE_LOST, 16);
    }
    else if (scenario == "actual" || scenario == "ada-actual" || scenario == "ampere-actual" || scenario == "turing-actual")
        actual_firmware_test(argc - 2, argv + 2, scenario == "actual" ? GspArchitecture::Blackwell : falcon_architecture);
    else if (scenario == "queue") queue_test();
    else if (scenario == "queue-snapshot") queue_snapshot_test();
    else if (scenario == "fsp-powering-up")
    {
        blackwell_power_test(Case::FspPoweringUp, PowerBehavior::ResetConfig, "gsp-static-info", G2D_OK, 1, false, true);
        puts("PASS GSP boot waits for FSP after PCI reset and completes the firmware handshake");
    }
    else if (scenario == "fsp-wpr-owned")
    {
        blackwell_power_test(Case::FspStartsWithActiveWpr, PowerBehavior::ResetConfig, "wpr-active", G2D_BUSY, 2, true,
                             false);
        puts("PASS active WPR detected after FSP readiness without starting DMA");
    }
    else if (scenario == "fsp-wpr-unreadable")
    {
        blackwell_power_test(Case::FspWprUnreadable, PowerBehavior::ResetConfig, "wpr-read", G2D_DEVICE_LOST, 2, true,
                             false);
        puts("PASS unreadable WPR rejected without starting DMA");
    }
    else if (scenario == "console-slow-counter")
    {
        boot_test(Case::ConsoleSlowCounter, "gsp-static-info", G2D_OK, true);
        puts("PASS Blackwell verified a slowly advancing display head on both sides of GSP boot");
    }
    else if (scenario == "console-head-fault-before")
    {
        boot_test(Case::ConsoleReadFaultBefore, "scanout-head-before", G2D_UNSUPPORTED, false);
        puts("PASS Blackwell changing MMIO fault values cannot authorize console DMA");
    }
    else if (scenario == "console-head-fault-after")
    {
        boot_test(Case::ConsoleReadFaultAfter, "scanout-head-after", G2D_DEVICE_LOST, true);
        puts("PASS Blackwell preserves GSP DMA and rejects an unreadable post-boot display head");
    }
    else if (scenario == "console-counter-reset")
    {
        boot_test(Case::ConsoleCounterReset, "scanout-head-before", G2D_UNSUPPORTED, false);
        puts("PASS Blackwell a backward counter reset does not prove active scanout");
    }
    else if (scenario == "boot")
    {
        boot_test(Case::Ready, "gsp-static-info", G2D_OK, true);
        boot_test(Case::Ready, "gsp-static-info", G2D_OK, true, false);
        boot_test(Case::ActiveWpr, "wpr-active", G2D_BUSY, false);
        boot_test(Case::FspOffline, "fsp-ready", G2D_TIMED_OUT, false);
        boot_test(Case::FspSlow, "gsp-static-info", G2D_OK, true, false);
        boot_test(Case::ShortRead, "firmware-read", G2D_INVALID, false);
        boot_test(Case::DmaFailure, "dma-image", G2D_NO_MEMORY, false);
        boot_test(Case::StaleMailbox, "fsp-status-queue", G2D_BUSY, false);
        boot_test(Case::StaleMailbox, "fsp-status-queue", G2D_BUSY, false, false);
        boot_test(Case::ShortRead, "firmware-read", G2D_INVALID, false, false);
        boot_test(Case::StaleBar, "pci-bar-identity", G2D_UNSUPPORTED, false);
        boot_test(Case::StaleBar, "pci-bar-identity", G2D_UNSUPPORTED, false, false);
        boot_test(Case::DecodeIgnored, "pci-memory-decode", G2D_DEVICE_LOST, false, false);
        boot_test(Case::PowerD2, "pci-power", G2D_UNSUPPORTED, false, false);
        boot_test(Case::BadPowerList, "pci-power", G2D_UNSUPPORTED, false, false);
        blackwell_power_test(Case::Ready, PowerBehavior::Normal, "gsp-static-info", G2D_OK, 1, false, true);
        blackwell_power_test(Case::Ready, PowerBehavior::Normal, "gsp-static-info", G2D_OK, 1, false, true, false);
        blackwell_power_test(Case::ShortRead, PowerBehavior::Normal, "firmware-read", G2D_INVALID, 2, true, false);
        blackwell_power_test(Case::StaleMailbox, PowerBehavior::Normal, "fsp-status-queue", G2D_BUSY, 2, true, false);
        blackwell_power_test(Case::NoFspAck, PowerBehavior::Normal, "fsp-response", G2D_TIMED_OUT, 1, false, true);
        blackwell_power_test(Case::Ready, PowerBehavior::IgnoreWake, "pci-d3hot", G2D_DEVICE_LOST, 1, true, false);
        blackwell_power_test(Case::Ready, PowerBehavior::IgnoreMasterDisable, "pci-d3hot", G2D_DEVICE_LOST, 0, true, false);
        blackwell_power_test(Case::Ready, PowerBehavior::LoseIdentity, "pci-d3hot", G2D_DEVICE_LOST, 1, false, false);
        blackwell_power_test(Case::Ready, PowerBehavior::MoveBar, "pci-bar-identity", G2D_UNSUPPORTED, 2, true, false);
        blackwell_power_test(Case::StaleMailbox, PowerBehavior::IgnoreSleep, "fsp-status-queue", G2D_BUSY, 2, false,
                             false, false);
        blackwell_power_test(Case::Console, PowerBehavior::Normal, "pci-power", G2D_UNSUPPORTED, 0, true, false);
        blackwell_power_test(Case::Ready, PowerBehavior::ResetConfig, "gsp-static-info", G2D_OK, 1, false, true);
        blackwell_power_test(Case::Ready, PowerBehavior::ResetConfig, "gsp-static-info", G2D_OK, 1, false, true, false);
        blackwell_power_test(Case::ShortRead, PowerBehavior::ResetConfig, "firmware-read", G2D_INVALID, 2, true, false);
        blackwell_power_test(Case::Ready, PowerBehavior::IgnoreBarRestore, "pci-d3hot-bar-restore", G2D_DEVICE_LOST, 2,
                             true, false);
        blackwell_power_test(Case::StaleBar, PowerBehavior::ResetConfig, "pci-d3hot-bar-snapshot", G2D_UNSUPPORTED, 0,
                             true, false);
        blackwell_power_test(Case::Console, PowerBehavior::ResetConfig, "pci-power", G2D_UNSUPPORTED, 0, true, false);
        puts("PASS NVIDIA Blackwell D3hot wake, reset BAR restoration, failure rollback and DMA ownership");
        boot_test(Case::NoFspAck, "fsp-response", G2D_TIMED_OUT, true);
        boot_test(Case::NoFspAck, "fsp-response", G2D_TIMED_OUT, true, false);
        boot_test(Case::BadAck, "fsp-response-format", G2D_DEVICE_LOST, true);
        boot_test(Case::FspError, "fsp-response", G2D_DEVICE_LOST, true);
        boot_test(Case::NoGspEvent, "gsp-init-done", G2D_TIMED_OUT, true);
        boot_test(Case::GspAccessDelay, "gsp-static-info", G2D_OK, true);
        boot_test(Case::GspTargetMaskTimeout, "gsp-target-mask", G2D_TIMED_OUT, true);
        boot_test(Case::GspPrivilegeTimeout, "gsp-priv-lockdown", G2D_TIMED_OUT, true);
        boot_test(Case::GspFmcError, "gsp-fmc-error", G2D_DEVICE_LOST, true);
        boot_test(Case::GspInactive, "gsp-riscv-active", G2D_DEVICE_LOST, true);
        puts("PASS NVIDIA FSP target-mask release, FMC errors, active RISC-V, and LibOS log pages");
        boot_test(Case::CpuSequencer, "gsp-sequence-format", G2D_INVALID, true);
        boot_test(Case::CpuSequenceReady, "gsp-static-info", G2D_OK, true);
        boot_test(Case::CpuSequenceTruncated, "gsp-sequence-format", G2D_INVALID, true);
        boot_test(Case::CpuSequenceRegister, "gsp-sequence-register", G2D_INVALID, true);
        boot_test(Case::CpuSequenceUnaligned, "gsp-sequence-register", G2D_INVALID, true);
        boot_test(Case::CpuSequenceSaveSlot, "gsp-sequence-format", G2D_INVALID, true);
        boot_test(Case::CpuSequenceCoreReset, "gsp-sequence-opcode", G2D_UNSUPPORTED, true);
        boot_test(Case::CpuSequenceResume, "gsp-sequence-opcode", G2D_UNSUPPORTED, true);
        boot_test(Case::CpuSequenceDelay, "gsp-sequence-delay", G2D_TIMED_OUT, true);
        boot_test(Case::CpuSequencePoll, "gsp-sequence-poll", G2D_TIMED_OUT, true);
        boot_test(Case::CpuSequenceAfterInit, "gsp-sequence-format", G2D_INVALID, true);
        boot_test(Case::CpuSequenceDuringGuest, "gsp-static-info", G2D_OK, true);
        boot_test(Case::GuestVersionRejected, "gsp-rpc-version", G2D_UNSUPPORTED, true);
        boot_test(Case::GuestVersionChanged, "gsp-rpc-version", G2D_UNSUPPORTED, true);
        boot_test(Case::GuestVersionTruncated, "gsp-guest-info", G2D_DEVICE_LOST, true);
        boot_test(Case::StaticInfoStale, "gsp-static-info", G2D_OK, true);
        falcon_boot_test(GspArchitecture::Turing, FalconCase::CpuSequence, "gsp-static-info", G2D_OK, 15);
        falcon_boot_test(GspArchitecture::Ampere, FalconCase::CpuSequence, "gsp-static-info", G2D_OK, 32);
        falcon_boot_test(GspArchitecture::Ada, FalconCase::CpuSequence, "gsp-static-info", G2D_OK, 32);
        puts("PASS NVIDIA GSP boot sequences, wire version handshake and matching RPC replies");
        boot_test(Case::StaticInfoTruncated, "gsp-static-info", G2D_DEVICE_LOST, true);
        boot_test(Case::StaticInfoBadVram, "gsp-static-info-vram", G2D_DEVICE_LOST, true);
        boot_test(Case::Console, "gsp-static-info", G2D_OK, true);
        boot_test(Case::Console, "pci-console-decode", G2D_UNSUPPORTED, false, false);
        boot_test(Case::ConsoleTooSmall, "gsp-console-region", G2D_UNSUPPORTED, true);
        boot_test(Case::ConsoleOverlap, "gsp-console-overlap", G2D_DEVICE_LOST, true);
        boot_test(Case::ConsoleInactive, "scanout-head-before", G2D_UNSUPPORTED, false);
        boot_test(Case::ConsoleStopped, "scanout-head-after", G2D_DEVICE_LOST, true);
    }
    else if (scenario == "guest-extension")
    {
        boot_test(Case::AdvisoryXidBeforeReady, "gsp-static-info", G2D_OK, true);
        boot_test(Case::GuestExtensionStale, "gsp-static-info", G2D_OK, true);
        boot_test(Case::GuestExtensionRejected, "gsp-guest-info-ext", G2D_DEVICE_LOST, true);
        boot_test(Case::GuestExtensionTimeout, "gsp-guest-info-ext", G2D_TIMED_OUT, true);
        boot_test(Case::RuntimeCpuSequence, "gsp-static-info", G2D_OK, true);
        puts("PASS NVIDIA runtime CPU sequence permits the matching control acknowledgement");
        puts("PASS NVIDIA R570 extended guest handshake, PCI location, matched reply and DMA ownership");
    }
    else if (scenario == "boards")
    {
        assert(!supports_blackwell_pci(0x8086, 0x2d59));
        boot_test(Case::Ready, "gsp-static-info", G2D_OK, true, true, {0x2b85, 0x1b2000a1, 32768, 202});
        boot_test(Case::Ready, "gsp-static-info", G2D_OK, true, true, {0x2c02, 0x1b3000a1, 16384, 203});
        boot_test(Case::Ready, "gsp-static-info", G2D_OK, true, false, {0x2f04, 0x1b5000a1, 12288, 205});
        boot_test(Case::Ready, "gsp-static-info", G2D_OK, true, true, {0x2d05, 0x1b6000a1, 8192, 206});
        boot_test(Case::Ready, "gsp-static-info", G2D_OK, true, true, {0x2d98, 0x1b7000a1, 8192, 207});
        boot_test(Case::Ready, "pci-id", G2D_UNSUPPORTED, false, false, {0x2684, 0x190000a1});
        boot_test(Case::StalePci, "pci-config", G2D_UNSUPPORTED, false, false);
        boot_test(Case::Ready, "architecture", G2D_UNSUPPORTED, false, false, {0x2d59, 0x1a0000a1});
        boot_test(Case::Ready, "architecture", G2D_UNSUPPORTED, false, true, {0x2d59, 0x1b4000a1});
        boot_test(Case::Ready, "architecture", G2D_UNSUPPORTED, false, true, {0x2d59, 0xffffffff});
        boot_test(Case::Ready, "vram-size", G2D_UNSUPPORTED, false, true, {0x2b85, 0x1b2000a1, 32769, 202});
    }
    else assert(false);
    printf("PASS NVIDIA %s\n", scenario.c_str());
}
