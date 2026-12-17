// SPDX-License-Identifier: Apache-2.0
// Original large-volume tests: immutable sparse base and bounded durable pages.
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include "ext4_sparse_test_device.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using Device = ext4_sparse_test::Device;
constexpr uint64_t timestamp = 1730000011;

static uint16_t u16(const uint8_t *p) { return uint16_t(p[0]) | uint16_t(p[1]) << 8; }
static uint32_t u32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

static void encode32(uint8_t *p, uint32_t value)
{
    for (unsigned index = 0; index < 4; ++index) p[index] = uint8_t(value >> (index * 8));
}

static xjext4::WriteDevice interface(Device &device)
{
    return {Device::read, Device::write, Device::flush, &device, device.bytes, nullptr};
}

struct Geometry
{
    uint64_t blocks, gdt;
    uint32_t block, groups, inodes, inodes_per_group, blocks_per_group;
    uint16_t descriptor;
};

static Geometry geometry(Device &device)
{
    uint8_t super[1024];
    assert(Device::read(&device, 1024, super, sizeof(super)));
    const bool wide = (u32(super + 0x60) & 0x80U) != 0;
    uint64_t blocks = u32(super + 4) | (wide ? uint64_t(u32(super + 0x150)) << 32 : 0);
    uint32_t block = 1024U << u32(super + 0x18), first = u32(super + 0x14);
    uint32_t per_group = u32(super + 0x20);
    return {blocks, uint64_t(first + 1) * block, block, uint32_t((blocks - first + per_group - 1) / per_group),
            u32(super), u32(super + 0x28), per_group, wide ? u16(super + 0xFE) : uint16_t(32)};
}

static uint32_t free_blocks(Device &device, const Geometry &format, unsigned group)
{
    uint8_t descriptor[64];
    assert(format.descriptor == sizeof(descriptor));
    assert(Device::read(&device, format.gdt + uint64_t(group) * format.descriptor, descriptor, sizeof(descriptor)));
    return u16(descriptor + 0xC) | uint32_t(u16(descriptor + 0x2C)) << 16;
}

struct Session
{
    std::unique_ptr<xjext4::WriteSession> writer = std::make_unique<xjext4::WriteSession>();
    std::unique_ptr<xjext4::WriteWorkspace> workspace = std::make_unique<xjext4::WriteWorkspace>();
    std::unique_ptr<void, void (*)(void *)> arena{nullptr, std::free};
    xjext4::WriteStorage storage{};

    explicit Session(Device &device)
    {
        xjext4::Size required = 0;
        const int result = xjext4::WriteSession::storage_size(interface(device), required);
        if (result) std::fprintf(stderr, "large sizing error %d\n", result);
        assert(!result && required && required < 256ULL * 1024 * 1024);
        arena.reset(std::aligned_alloc(64, (required + 63) & ~size_t(63)));
        assert(arena);
        // External callers promise aligned storage, not calloc semantics.
        // Poison every byte to expose uninitialized dynamic maps/counters.
        std::memset(arena.get(), 0xA5, required);
        storage = {arena.get(), required};
    }

    int open(Device &device)
    {
        return writer->open(interface(device), *workspace, nullptr, nullptr, &storage);
    }
};

static xjext4::Inode find(const xjext4::Volume &volume, const char *name)
{
    xjext4::Inode root{}, inode{};
    assert(volume.read_inode(2, root) == 0 && volume.lookup(root, name, inode) == 0);
    return inode;
}

static uint64_t first_physical(const xjext4::Inode &inode)
{
    assert(inode.flags & 0x80000U);
    assert(u16(inode.block_map) == 0xF30A && u16(inode.block_map + 2) && !u16(inode.block_map + 6));
    return u32(inode.block_map + 20) | uint64_t(u16(inode.block_map + 18)) << 32;
}

static void check_boundary(const xjext4::Volume &volume, bool empty)
{
    xjext4::Inode inode = find(volume, "boundary");
    assert(inode.size == (empty ? 0 : 39ULL * 4096));
    if (empty)
    {
        assert(!inode.blocks_512);
        return;
    }
    uint8_t bytes[4096];
    for (unsigned index = 0; index < 20; ++index)
    {
        xjext4::Size completed = 0;
        assert(volume.read(inode, uint64_t(index * 2) * sizeof(bytes), bytes, sizeof(bytes), completed) == 0 &&
               completed == sizeof(bytes));
        for (uint8_t byte : bytes) assert(byte == uint8_t(0x30 + index));
    }
}

static void normal(Device &device, const char *output, bool cross)
{
    const Geometry format = geometry(device);
    assert(format.groups > 128 && format.block == 4096);
    Session session(device);
    int error = session.open(device);
    if (error) std::fprintf(stderr, "large open error %d (%u groups)\n", error, format.groups);
    assert(!error);
    xjext4::Inode created{};
    assert(session.writer->create(2, "large-proof", 0100640, 1000, 1000, timestamp, created) == 0);
    if (cross) assert((created.number - 1) / format.inodes_per_group >= 128);
    std::vector<uint8_t> bytes(8209);
    for (size_t index = 0; index < bytes.size(); ++index) bytes[index] = uint8_t(index * 73 + 11);
    xjext4::Size completed = 0;
    assert(session.writer->pwrite(created.number, 0, bytes.data(), bytes.size(), timestamp, completed) == 0 &&
           completed == bytes.size());
    assert(session.writer->view().read_inode(created.number, created) == 0);
    const uint64_t physical = first_physical(created);
    if (cross) assert(physical / format.blocks_per_group >= 128);
    std::vector<uint8_t> actual(bytes.size());
    assert(session.writer->view().read(created, 0, actual.data(), actual.size(), completed) == 0 &&
           completed == actual.size() && actual == bytes);
    uint8_t attribute[600];
    std::memset(attribute, 0x53, sizeof(attribute));
    assert(session.writer->set_xattr(created.number, "user.large-volume", attribute, sizeof(attribute), 0,
                                      timestamp) == 0);
    assert(session.writer->rename(2, "large-proof", 2, "large-persisted", timestamp) == 0);
    if (cross)
    {
        check_boundary(session.writer->view(), false);
        uint32_t before127 = free_blocks(device, format, 127), before128 = free_blocks(device, format, 128);
        xjext4::Inode boundary = find(session.writer->view(), "boundary");
        assert(session.writer->truncate(boundary.number, 777, timestamp) == 0);
        assert(free_blocks(device, format, 127) == before127 + 1);
        assert(free_blocks(device, format, 128) == before128 + 1);
        assert(session.writer->view().read_inode(boundary.number, boundary) == 0 && boundary.size == 777 &&
               boundary.blocks_512 == 8);
        uint8_t remaining[777];
        assert(session.writer->view().read(boundary, 0, remaining, sizeof(remaining), completed) == 0 &&
               completed == sizeof(remaining));
        for (uint8_t byte : remaining) assert(byte == 0x30);
    }
    assert(session.writer->close() == 0);
    device.save_durable(output);
    std::printf("large normal passed: groups=%u inode=%u physical=%llu inode-group=%u data-group=%llu "
                "arena=%zu pages=%zu reads=%llu writes=%llu flushes=%llu\n", format.groups, created.number,
                static_cast<unsigned long long>(physical), (created.number - 1) / format.inodes_per_group,
                static_cast<unsigned long long>(physical / format.blocks_per_group), session.storage.bytes,
                device.durable_pages(), static_cast<unsigned long long>(device.reads),
                static_cast<unsigned long long>(device.writes), static_cast<unsigned long long>(device.flushes));
}

static void admission(Device &device)
{
    const Geometry format = geometry(device);
    Session session(device);
    xjext4::Size expected = 0;
    assert(xjext4::WriteSession::storage_size_for(format.blocks, format.inodes, format.groups, expected) == 0 &&
           expected == session.storage.bytes);
    const xjext4::WriteStorage cases[] = {
        {session.storage.data, expected - 1}, {nullptr, expected},
        {static_cast<uint8_t *>(session.storage.data) + 1, expected},
        {session.writer.get(), expected}, {session.workspace.get(), expected}};
    for (const auto &storage : cases)
    {
        auto writer = std::make_unique<xjext4::WriteSession>();
        xjext4::WriteStorage trial = storage;
        if (trial.data == session.writer.get()) trial.data = writer.get();
        const int error = writer->open(interface(device), *session.workspace, nullptr, nullptr, &trial);
        assert(error == (storage.bytes < expected ? -ENOSPC : -EINVAL));
        assert(!device.writes && !device.flushes && !device.operation);
    }
    for (auto candidate : {uint64_t(0), uint64_t(1), UINT64_MAX})
    {
        xjext4::Size required = 123;
        assert(xjext4::WriteSession::storage_size_for(candidate, format.inodes, format.groups, required) < 0 &&
               !required);
    }
    xjext4::Size required = 123;
    assert(xjext4::WriteSession::storage_size_for(format.blocks, format.inodes, 0, required) == -EINVAL &&
           !required);
    assert(session.open(device) == 0);
    const uint64_t operations = device.operation;
    assert(session.open(device) == -EBUSY && device.operation == operations);
    assert(session.writer->close() == 0);
    std::printf("large capacity/alignment/overlap admission passed with zero rejected writes; arena=%zu\n",
                session.storage.bytes);
}

static void alias(Device &device)
{
    const Geometry format = geometry(device);
    assert(format.groups > 128);
    uint8_t super[1024], first[64], high[64];
    assert(Device::read(&device, 1024, super, sizeof(super)));
    assert(!(u32(super + 0x64) & 0x410U)); // Fixture deliberately disables metadata/GDT checksums.
    assert(Device::read(&device, format.gdt, first, sizeof(first)));
    const uint64_t offset = format.gdt + uint64_t(128) * format.descriptor;
    assert(Device::read(&device, offset, high, sizeof(high)));
    encode32(high, u32(first));
    encode32(high + 0x20, u32(first + 0x20));
    device.seed_bytes(offset, high, sizeof(high));
    Session session(device);
    const int error = session.open(device);
    assert(error == -EUCLEAN && !device.writes && !device.flushes && !device.operation);
    std::puts("high-group metadata bitmap alias rejected before target writes");
}

static uint32_t orphan_head(Device &device)
{
    uint8_t value[4];
    assert(Device::read(&device, 1024 + 0xE8, value, sizeof(value)));
    return u32(value);
}

static void cuts(Device &device, const char *directory)
{
    const auto baseline = device.snapshot();
    uint64_t calls = 0;
    {
        Session session(device);
        assert(session.open(device) == 0);
        const xjext4::Inode boundary = find(session.writer->view(), "boundary");
        assert(session.writer->truncate(boundary.number, 0, timestamp) == 0);
        assert(session.writer->close() == 0);
        calls = device.operation;
    }
    unsigned snapshots = 0, recoveries = 0;
    for (bool through : {false, true})
    {
        for (bool persisted : {false, true})
        {
            bool saved_orphan = false;
            for (uint64_t cut = 0; cut < calls; ++cut)
            {
                device.restore(baseline);
                device.write_through = through;
                device.failed_persists = persisted;
                device.fail_at = int64_t(cut);
                {
                    Session session(device);
                    int error = session.open(device);
                    if (!error)
                    {
                        const xjext4::Inode boundary = find(session.writer->view(), "boundary");
                        error = session.writer->truncate(boundary.number, 0, timestamp);
                    }
                    if (!error) error = session.writer->close();
                    assert(error < 0);
                    if (session.writer->failed())
                    {
                        const uint64_t stopped = device.operation;
                        assert(session.writer->sync() < 0 && session.writer->close() < 0 &&
                               stopped == device.operation);
                    }
                }
                device.crash();
                if (!saved_orphan && orphan_head(device))
                {
                    const std::string path = std::string(directory) + "/orphan-" +
                                             (through ? "through" : "back") + (persisted ? "-landed" : "-lost") +
                                             ".delta";
                    device.save_durable(path.c_str());
                    saved_orphan = true;
                    ++snapshots;
                }
                {
                    Session recovery(device);
                    const int error = recovery.open(device);
                    if (error) std::fprintf(stderr, "large recovery error=%d cut=%llu/%llu through=%d landed=%d\n",
                                           error, static_cast<unsigned long long>(cut),
                                           static_cast<unsigned long long>(calls), through, persisted);
                    assert(!error);
                    const xjext4::Inode inode = find(recovery.writer->view(), "boundary");
                    assert(inode.size == 0 || inode.size == 39ULL * 4096);
                    check_boundary(recovery.writer->view(), !inode.size);
                    assert(recovery.writer->close() == 0 && !orphan_head(device));
                }
                ++recoveries;
            }
            assert(saved_orphan);
        }
    }
    const std::string final = std::string(directory) + "/native-recovered.delta";
    device.save_durable(final.c_str());
    std::printf("large cross-group durable cuts passed: %llu I/O positions, %u native recoveries, "
                "%u Linux orphan snapshots\n", static_cast<unsigned long long>(calls), recoveries, snapshots);
}

static void high_held_orphan(Device &device, const char *directory)
{
    const Geometry format = geometry(device);
    constexpr uint32_t number = 4194305; // First bit beyond the previous 524288-byte held-orphan array.
    assert(format.inodes > number);
    Device::Snapshot pending;
    {
        Session session(device);
        assert(session.open(device) == 0);
        xjext4::Inode inode = find(session.writer->view(), "high-orphan");
        assert(inode.number == number);
        const char first[] = "high inode original bytes", tail[] = "held after unlink";
        xjext4::Size completed = 0;
        assert(session.writer->pwrite(number, 0, first, sizeof(first), timestamp, completed) == 0 &&
               completed == sizeof(first));
        assert(session.writer->unlink(2, "high-orphan", timestamp, true) == 0);
        assert(orphan_head(device) == number);
        const uint64_t stopped = device.operation;
        assert(session.writer->close() == -EBUSY && device.operation == stopped && !session.writer->failed());
        assert(session.writer->pwrite(number, 8197, tail, sizeof(tail), timestamp, completed) == 0 &&
               completed == sizeof(tail));
        assert(session.writer->view().read_inode(number, inode) == 0 && !inode.links &&
               inode.size == 8197 + sizeof(tail));
        uint8_t check[sizeof(tail)];
        assert(session.writer->view().read(inode, 8197, check, sizeof(check), completed) == 0 &&
               completed == sizeof(check) && !std::memcmp(check, tail, sizeof(tail)));
        assert(session.writer->sync() == 0);
        pending = device.snapshot();
        const std::string path = std::string(directory) + "/high-held.delta";
        device.save_durable(path.c_str());
        const uint32_t group = (number - 1) / format.inodes_per_group;
        uint8_t before[64], after[64];
        const uint64_t descriptor_offset = format.gdt + uint64_t(group) * format.descriptor;
        assert(Device::read(&device, descriptor_offset, before, sizeof(before)));
        assert(session.writer->reclaim_orphan(number) == 0 && session.writer->reclaim_orphan(number) == 0 &&
               !orphan_head(device));
        assert(session.writer->view().read_inode(number, inode) == -ENOENT);
        assert(Device::read(&device, descriptor_offset, after, sizeof(after)));
        const uint32_t old_free = u16(before + 0xE) | uint32_t(u16(before + 0x2E)) << 16;
        const uint32_t new_free = u16(after + 0xE) | uint32_t(u16(after + 0x2E)) << 16;
        assert(new_free == old_free + 1 && session.writer->close() == 0);
        const std::string clean = std::string(directory) + "/high-reclaimed.delta";
        device.save_durable(clean.c_str());
    }
    // A reboot drops every FD hold. Recover the independently saved pending
    // high-inode orphan using new session/storage, not the prior live bitset.
    device.restore(pending);
    {
        Session recovery(device);
        assert(recovery.open(device) == 0);
        xjext4::Inode inode;
        assert(recovery.writer->view().read_inode(number, inode) == -ENOENT && !orphan_head(device));
        assert(recovery.writer->close() == 0);
        const std::string clean = std::string(directory) + "/high-reboot-recovered.delta";
        device.save_durable(clean.c_str());
    }
    std::puts("large inode 4194305 held unlink/write, final reclaim and cold orphan recovery passed");
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    Device device(argv[2]);
    const std::string mode = argv[1];
    if (mode == "normal") normal(device, argv[3], std::string(argv[4]) == "cross");
    else if (mode == "admission") admission(device);
    else if (mode == "alias") alias(device);
    else if (mode == "cuts") cuts(device, argv[3]);
    else if (mode == "high-held") high_held_orphan(device, argv[3]);
    else assert(false);
}
