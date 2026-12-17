// SPDX-License-Identifier: Apache-2.0
// Original adversarial tests of the bounded writer's on-disk boundaries.
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

static uint16_t le16(const uint8_t *p) { return uint16_t(p[0]) | uint16_t(p[1]) << 8; }
static uint32_t le32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
static void put16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
static uint32_t crc(uint32_t seed, const uint8_t *p, size_t size)
{
    for (size_t i = 0; i < size; ++i)
    {
        seed ^= p[i];
        for (unsigned bit = 0; bit < 8; ++bit) seed = (seed >> 1) ^ ((seed & 1) ? 0x82f63b78U : 0);
    }
    return seed;
}

struct Device
{
    std::vector<uint8_t> image;
    std::vector<uint64_t> journal;
    unsigned writes = 0;
    unsigned flushes = 0;
    unsigned block_size = 0;
    bool journal_only = false;
};

static bool read_device(void *context, uint64_t offset, void *out, xjext4::Size size)
{
    auto &device = *static_cast<Device *>(context);
    assert(offset <= device.image.size() && size <= device.image.size() - offset);
    std::memcpy(out, device.image.data() + offset, size);
    return true;
}
static bool write_device(void *context, uint64_t offset, const void *in, xjext4::Size size)
{
    auto &device = *static_cast<Device *>(context);
    ++device.writes;
    assert(offset <= device.image.size() && size <= device.image.size() - offset);
    if (device.journal_only &&
        std::find(device.journal.begin(), device.journal.end(), offset / device.block_size) == device.journal.end())
        return false;
    std::memcpy(device.image.data() + offset, in, size);
    return true;
}
static bool flush_device(void *context)
{
    ++static_cast<Device *>(context)->flushes;
    return true; // This test device writes through.
}
static xjext4::WriteDevice interface(Device &device)
{
    return {read_device, write_device, flush_device, &device, device.image.size(), nullptr};
}

static uint64_t descriptor_address(const Device &device, uint32_t group)
{
    const auto *super = device.image.data() + 1024;
    uint16_t descriptor = (le32(super + 0x60) & 0x80U) ? le16(super + 0xfe) : 32;
    return uint64_t(le32(super + 0x14) + 1) * device.block_size + uint64_t(group) * descriptor;
}
static uint64_t field_block(const Device &device, const uint8_t *descriptor, unsigned low, unsigned high)
{
    bool wide = (le32(device.image.data() + 1024 + 0x60) & 0x80U) != 0;
    return le32(descriptor + low) | (wide ? uint64_t(le32(descriptor + high)) << 32 : 0);
}
static uint64_t inode_address(const Device &device, uint32_t number)
{
    const auto *super = device.image.data() + 1024;
    uint32_t per_group = le32(super + 0x28);
    const auto *descriptor = device.image.data() + descriptor_address(device, (number - 1) / per_group);
    return field_block(device, descriptor, 8, 0x28) * device.block_size +
           uint64_t((number - 1) % per_group) * le16(super + 0x58);
}
static void inode_checksum(Device &device, uint32_t number)
{
    const auto *super = device.image.data() + 1024;
    assert(le32(super + 0x64) & 0x400U);
    auto *raw = device.image.data() + inode_address(device, number);
    uint32_t seed = (le32(super + 0x60) & 0x2000U) ? le32(super + 0x270) : crc(0xffffffffU, super + 0x68, 16);
    uint8_t numbers[8];
    put32(numbers, number);
    put32(numbers + 4, le32(raw + 0x64));
    seed = crc(seed, numbers, sizeof(numbers));
    put16(raw + 0x7c, 0);
    bool high = le16(super + 0x58) > 128 && le16(raw + 0x80) >= 4;
    if (high) put16(raw + 0x82, 0);
    uint32_t value = crc(seed, raw, le16(super + 0x58));
    put16(raw + 0x7c, uint16_t(value));
    if (high) put16(raw + 0x82, uint16_t(value >> 16));
}
static void mark_recovery(Device &device)
{
    auto *super = device.image.data() + 1024;
    put32(super + 0x60, le32(super + 0x60) | 4U);
    put32(super + 0x3fc, crc(0xffffffffU, super, 0x3fc));
}

static std::vector<uint64_t> inline_blocks(const xjext4::Inode &inode, unsigned size)
{
    assert((inode.flags & 0x80000U) && le16(inode.block_map) == 0xf30a && !le16(inode.block_map + 6));
    std::vector<uint64_t> result(inode.size / size);
    for (unsigned index = 0; index < le16(inode.block_map + 2); ++index)
    {
        const auto *extent = inode.block_map + 12 + index * 12;
        uint32_t first = le32(extent);
        uint32_t count = le16(extent + 4);
        uint64_t block = le32(extent + 8) | uint64_t(le16(extent + 6)) << 32;
        assert(count <= 0x8000 && first <= result.size() && count <= result.size() - first);
        for (unsigned i = 0; i < count; ++i) result[first + i] = block + i;
    }
    assert(std::find(result.begin(), result.end(), 0) == result.end());
    return result;
}
static void set_extent(Device &device, uint32_t number, uint64_t block, bool external)
{
    auto *map = device.image.data() + inode_address(device, number) + 0x28;
    std::memset(map, 0, 60);
    put16(map, 0xf30a);
    put16(map + 2, 1);
    put16(map + 4, 4);
    put16(map + 6, external ? 1 : 0);
    if (external)
    {
        put32(map + 16, uint32_t(block));
        put16(map + 20, uint16_t(block >> 32));
    }
    else
    {
        put16(map + 16, 1);
        put16(map + 18, uint16_t(block >> 32));
        put32(map + 20, uint32_t(block));
    }
    inode_checksum(device, number);
}
static void rejected_open(Device &device, xjext4::WriteWorkspace &workspace)
{
    auto session = std::make_unique<xjext4::WriteSession>();
    const auto before = device.image;
    device.writes = device.flushes = 0;
    assert(session->open(interface(device), workspace) < 0);
    assert(!device.writes && !device.flushes && before == device.image);
}

static bool journal_read(void *context, uint64_t block, void *out, uint32_t size)
{
    return read_device(context, block * size, out, size);
}
static bool journal_write(void *context, uint64_t block, const void *in, uint32_t size)
{
    return write_device(context, block * size, in, size);
}
static bool journal_map(void *context, uint32_t logical, uint64_t &physical)
{
    const auto &blocks = static_cast<Device *>(context)->journal;
    if (logical >= blocks.size()) return false;
    physical = blocks[logical];
    return true;
}
static void forge_pending(Device &device, uint64_t target, const std::vector<uint8_t> &after)
{
    mark_recovery(device);
    auto *super = device.image.data() + 1024;
    xjext4::JournalDevice backend{};
    backend.context = &device;
    backend.read = journal_read;
    backend.write = journal_write;
    backend.flush = flush_device;
    backend.map = journal_map;
    backend.filesystem_blocks = device.image.size() / device.block_size;
    backend.journal_bytes = uint64_t(device.journal.size()) * device.block_size;
    backend.block_size = device.block_size;
    backend.mapped_blocks = unsigned(device.journal.size());
    std::copy(super + 0x68, super + 0x78, backend.uuid);
    auto journal = std::make_unique<xjext4::Journal>();
    assert(journal->open(backend) == 0);
    xjext4::BlockUpdate update{target, after.data()};
    // Publish a complete log, then simulate failure at the first home write.
    device.journal_only = true;
    assert(journal->commit(&update, 1) == -EIO && journal->has_pending());
    device.journal_only = false;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    Device fixture;
    std::ifstream input(argv[1], std::ios::binary);
    fixture.image.assign(std::istreambuf_iterator<char>(input), {});
    assert(fixture.image.size() >= 2048);
    fixture.block_size = 1024U << le32(fixture.image.data() + 1024 + 0x18);
    xjext4::Volume volume{};
    assert(volume.mount(read_device, &fixture, fixture.image.size()) == 0);
    xjext4::Inode root{}, target{}, journal{};
    assert(volume.read_inode(2, root) == 0 && volume.lookup(root, "target", target) == 0);
    assert(volume.read_inode(8, journal) == 0);
    fixture.journal = inline_blocks(journal, fixture.block_size);
    auto workspace = std::make_unique<xjext4::WriteWorkspace>();
    const auto *descriptor = fixture.image.data() + descriptor_address(fixture, 0);
    uint64_t bitmap = field_block(fixture, descriptor, 0, 0x20);
    uint64_t table = field_block(fixture, descriptor, 8, 0x28);

    for (uint64_t block : {bitmap, table})
    {
        Device device = fixture;
        set_extent(device, 8, block, false);
        rejected_open(device, *workspace);
    }
    {
        Device device = fixture;
        set_extent(device, 8, bitmap, true);
        rejected_open(device, *workspace);
    }
    {
        Device device = fixture;
        auto *raw = device.image.data() + inode_address(device, 8);
        put32(raw + 0x20, le32(raw + 0x20) & ~0x80000U);
        std::memset(raw + 0x28, 0, 60);
        for (unsigned i = 0; i < 12; ++i) put32(raw + 0x28 + i * 4, uint32_t(fixture.journal[i]));
        // logical1 was already inventoried as journal data when logical12
        // discovers the same physical block as its indirect mapping node.
        put32(raw + 0x28 + 12 * 4, uint32_t(fixture.journal[1]));
        inode_checksum(device, 8);
        rejected_open(device, *workspace);
    }
    {
        Device device = fixture;
        set_extent(device, target.number, fixture.journal[0], true);
        auto session = std::make_unique<xjext4::WriteSession>();
        assert(session->open(interface(device), *workspace) == 0);
        unsigned writes = device.writes, flushes = device.flushes;
        uint8_t data = 1;
        xjext4::Size completed = 42;
        // Unwritten conversion is supported now, so a journal-storage alias is
        // corruption rather than an unsupported operation. It must still be
        // rejected before touching either the log or home storage.
        assert(session->pwrite(target.number, 0, &data, 1, 1730000000, completed) == -EUCLEAN);
        assert(!completed && session->failed() && writes == device.writes && flushes == device.flushes);
        assert(session->close() < 0 && writes == device.writes && flushes == device.flushes);
    }
    {
        Device device = fixture;
        const auto *extent = target.block_map + 12;
        uint64_t physical = le32(extent + 8) | uint64_t(le16(extent + 6)) << 32;
        auto *raw = device.image.data() + inode_address(device, target.number);
        put32(raw + 0x68, uint32_t(physical));
        put16(raw + 0x76, uint16_t(physical >> 32));
        inode_checksum(device, target.number);
        auto session = std::make_unique<xjext4::WriteSession>();
        assert(session->open(interface(device), *workspace) == 0);
        unsigned writes = device.writes, flushes = device.flushes;
        uint8_t data = 1;
        xjext4::Size completed = 42;
        assert(session->pwrite(target.number, 0, &data, 1, 1730000000, completed) == -EUCLEAN);
        assert(!completed && session->failed() && writes == device.writes && flushes == device.flushes);
        assert(session->close() < 0 && writes == device.writes && flushes == device.flushes);
    }
    if (fixture.block_size > 1024)
    {
        Device device = fixture;
        mark_recovery(device);
        // The superblock and its checksum are unchanged. Only the comparison
        // with the home block can reject a modification to its boot area.
        std::vector<uint8_t> after(device.image.begin(), device.image.begin() + device.block_size);
        after[511] ^= 1;
        forge_pending(device, 0, after);
        rejected_open(device, *workspace);
    }
    {
        Device device = fixture;
        // An allocated data block still requires its owning inode in the
        // validated transaction, even though the old data bytes are unused.
        const auto *extent = target.block_map + 12;
        uint64_t physical = le32(extent + 8) | uint64_t(le16(extent + 6)) << 32;
        forge_pending(device, physical, std::vector<uint8_t>(device.block_size, 0x72));
        rejected_open(device, *workspace);
    }
    for (unsigned kind = 0; kind < 4; ++kind)
    {
        Device device = fixture;
        uint64_t target_block = 1024 / device.block_size;
        if (kind)
        {
            uint32_t number = kind == 1 ? 8 : target.number;
            auto *raw = device.image.data() + inode_address(device, number);
            if (kind == 3)
                raw[0x10] ^= 1; // Allowed field, but the logged after-image checksum must still be valid.
            else
            {
                raw[0x28 + 20] ^= 1; // A checksummed mapping edit is outside the replay policy.
                inode_checksum(device, number);
            }
            target_block = inode_address(device, number) / device.block_size;
        }
        std::vector<uint8_t> after(device.image.begin() + target_block * device.block_size,
                                   device.image.begin() + (target_block + 1) * device.block_size);
        device.image = fixture.image;
        forge_pending(device, target_block, after);
        rejected_open(device, *workspace);
    }
    std::cout << "journal metadata/data aliases, external maps, xattr aliases, and forbidden replay rejected\n";
}
