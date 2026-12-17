// SPDX-License-Identifier: Apache-2.0
// Original formatter storage/geometry checks; no external filesystem source.
#include "../OpenXJ380/driver/fs/ext4/format.h"
#include "../OpenXJ380/driver/fs/ext4/native.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

namespace
{
constexpr uint64_t MiB = 1048576, Block = 4096, Group = 32768;

struct Device
{
    int fd = -1;
    uint64_t reads = 0, writes = 0, flushes = 0, physical_writes = 0;
    const xjext4::FormatGeometry *geometry = nullptr;
};

bool read(void *opaque, uint64_t offset, void *output, size_t bytes)
{
    auto &device = *static_cast<Device *>(opaque);
    ++device.reads;
    return device.fd >= 0 && pread(device.fd, output, bytes, off_t(offset)) == ssize_t(bytes);
}

bool write(void *opaque, uint64_t offset, const void *input, size_t bytes)
{
    auto &device = *static_cast<Device *>(opaque);
    ++device.writes;
    assert(device.fd >= 0 && bytes == Block);
    const auto *data = static_cast<const uint8_t *>(input);
    size_t super = offset ? 0 : 1024;
    if (data[super + 0x38] == 0x53 && data[super + 0x39] == 0xef && data[super + 0x3a] == 1)
        assert(device.geometry->metadata_durable && device.geometry->publication_started);
    // This backend is created once with O_TRUNC and ftruncate: every byte is
    // initially zero. Account for every real formatter callback, but preserve
    // zero writes as equivalent sparse holes instead of consuming 514 MiB for
    // empty inode tables. Never use this shortcut on an existing filesystem.
    bool zero = true;
    for (size_t index = 0; index < bytes && zero; ++index) zero = data[index] == 0;
    if (zero) return true;
    ++device.physical_writes;
    return pwrite(device.fd, data, bytes, off_t(offset)) == ssize_t(bytes);
}

bool flush(void *opaque)
{
    auto &device = *static_cast<Device *>(opaque);
    ++device.flushes;
    return device.fd >= 0 && fsync(device.fd) == 0;
}

xjext4::FormatOptions options()
{
    xjext4::FormatOptions result{};
    for (unsigned index = 0; index < sizeof(result.uuid); ++index) result.uuid[index] = uint8_t(index + 1);
    result.journal_mib = 4;
    result.time_seconds = 1730000000;
    std::memcpy(result.label, "LARGE-NATIVE", 12);
    return result;
}

struct Arena
{
    std::vector<uint32_t> memory;
    xjext4::FormatStorage storage{};

    explicit Arena(uint64_t bytes)
    {
        size_t required = 0;
        assert(xjext4::format_storage_size(bytes, required) == 0);
        memory.resize((required + 3) / 4);
        storage = {memory.data(), required};
    }
};

bool backup(uint32_t number)
{
    if (number < 2) return true;
    for (uint32_t base : {3U, 5U, 7U})
    {
        uint32_t value = number;
        while (value % base == 0) value /= base;
        if (value == 1) return true;
    }
    return false;
}

void check_layout(const xjext4::FormatGeometry &geometry, const xjext4::FormatStorage &storage)
{
    using Range = std::pair<uint64_t, uint64_t>;
    std::vector<Range> ranges;
    for (uint32_t group = 0; group < geometry.groups; ++group)
    {
        xjext4::FormatGroupLocation location{};
        assert(xjext4::format_group_location(geometry, &storage, group, location) == 0);
        if (group < 128)
        {
            assert(location.block_bitmap == geometry.block_bitmap[group]);
            assert(location.inode_bitmap == geometry.inode_bitmap[group]);
            assert(location.inode_table == geometry.inode_table[group]);
        }
        ranges.push_back({location.block_bitmap, 1});
        ranges.push_back({location.inode_bitmap, 1});
        ranges.push_back({location.inode_table, 512});
        if (backup(group)) ranges.push_back({uint64_t(group) * Group, 1 + geometry.gdt_blocks});
    }
    ranges.push_back({geometry.journal_first, geometry.journal_blocks});
    ranges.push_back({geometry.root_block, 1});
    ranges.push_back({geometry.lost_found_block, 1});
    std::sort(ranges.begin(), ranges.end());
    uint64_t used = 0, previous_end = 0;
    for (const auto &range : ranges)
    {
        assert(range.first >= previous_end && range.second <= geometry.blocks - range.first);
        previous_end = range.first + range.second;
        used += range.second;
    }
    assert(geometry.free_blocks == geometry.blocks - used);
    xjext4::FormatGroupLocation invalid{1, 2, 3};
    assert(xjext4::format_group_location(geometry, &storage, geometry.groups, invalid) == -EINVAL);
    assert(!invalid.block_bitmap && !invalid.inode_bitmap && !invalid.inode_table);
}

void plans()
{
    auto work = std::make_unique<xjext4::FormatWorkspace>();
    std::memset(work->allocated, 0xa5, sizeof(work->allocated));
    auto config = options();
    const uint64_t sizes[] = {32 * MiB, 16384 * MiB, 16384 * MiB + Block,
                              32768 * MiB + Block, 1ULL << 40, 0xffffffffULL * Block};
    for (uint64_t bytes : sizes)
    {
        Device device;
        xjext4::Ext4FormatDevice io{&device, read, write, flush, bytes};
        xjext4::FormatGeometry geometry{};
        Arena memory(bytes);
        assert(xjext4::plan_format(io, config, *work, geometry, &memory.storage) == 0);
        assert(geometry.blocks == bytes / Block);
        assert(geometry.groups == (bytes / Block - 1) / Group + 1);
        assert(!device.reads && !device.writes && !device.flushes);
        for (uint8_t value : work->allocated) assert(value == 0xa5);
        check_layout(geometry, memory.storage);
        if (bytes == 1ULL << 40) assert(memory.storage.bytes < MiB);
        if (geometry.groups <= 128) assert(memory.storage.bytes == 0);
        else
        {
            xjext4::FormatStorage bad[] = {
                {}, {memory.memory.data(), memory.storage.bytes - 1},
                {static_cast<uint8_t *>(memory.storage.data) + 1, memory.storage.bytes},
                {reinterpret_cast<void *>(uintptr_t(-1) & ~uintptr_t(3)), memory.storage.bytes},
                {work.get(), memory.storage.bytes}, {&geometry, memory.storage.bytes}
            };
            for (const auto &view : bad)
            {
                geometry.metadata_durable = geometry.publication_started = geometry.primary_attempted = true;
                assert(xjext4::plan_format(io, config, *work, geometry, &view) < 0);
                assert(!geometry.metadata_durable && !geometry.publication_started && !geometry.primary_attempted);
                assert(xjext4::format(io, config, *work, geometry, &view) < 0);
                assert(!device.reads && !device.writes && !device.flushes);
            }
            assert(xjext4::plan_format(io, config, *work, geometry) == -ENOMEM);
        }
    }
    const uint64_t invalid_sizes[] = {0, 31 * MiB, 32 * MiB + 1, 1ULL << 44};
    for (uint64_t bytes : invalid_sizes)
    {
        size_t required = 123;
        assert(xjext4::format_storage_size(bytes, required) < 0 && required == 0);
    }
    // A final mandatory backup group must contain its complete GDT copy.
    Device device;
    uint64_t bytes = 243 * Group * Block + Block;
    xjext4::Ext4FormatDevice io{&device, read, write, flush, bytes};
    xjext4::FormatGeometry geometry{};
    Arena memory(bytes);
    assert(xjext4::plan_format(io, config, *work, geometry, &memory.storage) == -ENOSPC);
    assert(!device.reads && !device.writes && !device.flushes);
    std::puts("large format plans, 32-bit edge, arena refusals and zero-I/O checks passed");
}

void format_file(const char *path, uint64_t bytes)
{
    Device device;
    device.fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(device.fd >= 0 && ftruncate(device.fd, off_t(bytes)) == 0);
    auto work = std::make_unique<xjext4::FormatWorkspace>();
    xjext4::FormatGeometry geometry{};
    device.geometry = &geometry;
    Arena memory(bytes);
    xjext4::Ext4FormatDevice io{&device, read, write, flush, bytes};
    assert(xjext4::format(io, options(), *work, geometry, &memory.storage) == 0);
    assert(geometry.metadata_durable && geometry.publication_started && geometry.primary_attempted);
    check_layout(geometry, memory.storage);
    xjext4::Volume volume;
    assert(volume.mount(read, &device, bytes) == 0);
    xjext4::Inode root, journal;
    assert(volume.read_inode(2, root) == 0 && root.size == Block);
    assert(volume.read_inode(8, journal) == 0 && journal.size == 4 * MiB);
    std::printf("large format passed: %u groups, %llu callbacks, %llu nonzero writes, %llu flushes\n",
                geometry.groups, static_cast<unsigned long long>(device.writes),
                static_cast<unsigned long long>(device.physical_writes),
                static_cast<unsigned long long>(device.flushes));
    assert(close(device.fd) == 0);
}
} // namespace

int main(int argc, char **argv)
{
    if (argc == 2 && std::string(argv[1]) == "plan") plans();
    else
    {
        assert(argc == 3);
        format_file(argv[1], std::stoull(argv[2]));
    }
}
