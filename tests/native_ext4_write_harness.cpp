// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

static_assert(std::is_trivially_default_constructible<xjext4::WriteDevice>::value,
              "calloc-owned sessions require a trivial WriteDevice");
static_assert(std::is_trivially_default_constructible<xjext4::Performance>::value,
              "caller-owned performance counters support zero-filled storage");
static_assert(std::is_trivially_default_constructible<xjext4::JournalDevice>::value,
              "calloc-owned sessions require a trivial JournalDevice");
static_assert(std::is_trivially_default_constructible<xjext4::Journal>::value,
              "calloc-owned sessions require a trivial Journal");
static_assert(std::is_trivially_default_constructible<xjext4::WriteSession>::value,
              "kernel sessions are zero-initialized in allocated storage");

struct Device
{
    std::vector<uint8_t> current;
    std::vector<uint8_t> durable;
    int calls = 0;
    unsigned writes = 0;
    unsigned reads = 0;
    int cut = -1;
    bool through = false;
    bool fail_reads = false;
    bool reject_flush = false;
    uint64_t short_offset = ~uint64_t(0);
    xjext4::Size short_bytes = 0;
    bool short_written = false;
    xjext4::Size write_limit = 64 * 1024;
    std::vector<uint64_t> wide_offsets;
};

static bool read_device(void *context, uint64_t offset, void *output, xjext4::Size bytes)
{
    auto &device = *static_cast<Device *>(context);
    ++device.reads;
    assert(offset <= device.current.size() && bytes <= device.current.size() - offset);
    if (device.fail_reads) return false;
    std::memcpy(output, device.current.data() + offset, bytes);
    return true;
}

static bool write_device(void *context, uint64_t offset, const void *input, xjext4::Size bytes)
{
    auto &device = *static_cast<Device *>(context);
    ++device.writes;
    assert(offset <= device.current.size() && bytes <= device.current.size() - offset);
    assert(bytes <= device.write_limit);
    if (bytes == 128 * 1024) device.wide_offsets.push_back(offset);
    if (device.calls++ == device.cut) return false;
    // The target block may be in the middle of a gathered checkpoint.
    if (!device.short_written && offset <= device.short_offset && device.short_offset - offset < bytes)
    {
        size_t prefix = device.short_offset - offset + device.short_bytes;
        assert(prefix < bytes);
        std::memcpy(device.current.data() + offset, input, prefix);
        std::memcpy(device.durable.data() + offset, input, prefix);
        device.short_written = true;
        return false;
    }
    std::memcpy(device.current.data() + offset, input, bytes);
    if (device.through) std::memcpy(device.durable.data() + offset, input, bytes);
    return true;
}

static bool flush_device(void *context)
{
    auto &device = *static_cast<Device *>(context);
    if (device.calls++ == device.cut || device.reject_flush) return false;
    device.durable = device.current;
    return true;
}

static xjext4::WriteDevice interface(Device &device)
{
    return {read_device, write_device, flush_device, &device, device.current.size(), nullptr};
}

static uint16_t le16(const uint8_t *p) { return uint16_t(p[0]) | uint16_t(p[1]) << 8; }
static uint32_t le32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

static uint64_t inode_address(const Device &device, uint32_t number, uint64_t *bitmap_address = nullptr)
{
    const auto *super = device.current.data() + 1024;
    const uint32_t size = 1024U << le32(super + 0x18);
    const uint32_t per_group = le32(super + 0x28);
    const bool wide = (le32(super + 0x60) & 0x80U) != 0;
    const uint16_t descriptor_size = wide ? le16(super + 0xfe) : 32;
    const auto *descriptor = device.current.data() + uint64_t(le32(super + 0x14) + 1) * size +
                             uint64_t((number - 1) / per_group) * descriptor_size;
    uint64_t table = le32(descriptor + 8);
    if (wide) table |= uint64_t(le32(descriptor + 0x28)) << 32;
    if (bitmap_address)
    {
        uint64_t bitmap = le32(descriptor + 4);
        if (wide) bitmap |= uint64_t(le32(descriptor + 0x24)) << 32;
        *bitmap_address = bitmap * size;
    }
    return table * size + uint64_t((number - 1) % per_group) * le16(super + 0x58);
}

static xjext4::Inode locate(const xjext4::Volume &volume, const char *name)
{
    xjext4::Inode root, inode;
    assert(volume.read_inode(2, root) == 0);
    assert(volume.lookup(root, name, inode) == 0);
    return inode;
}

static std::vector<uint8_t> read_file(const xjext4::Volume &volume, uint32_t number)
{
    xjext4::Inode inode;
    assert(volume.read_inode(number, inode) == 0);
    std::vector<uint8_t> output(inode.size);
    xjext4::Size done = 0;
    assert(volume.read(inode, 0, output.data(), output.size(), done) == 0);
    assert(done == output.size());
    return output;
}

static void save(const char *path, const std::vector<uint8_t> &bytes)
{
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    assert(out.good());
}

int main(int argc, char **argv)
{
    assert(argc == 4);
    Device device;
    std::ifstream input(argv[2], std::ios::binary);
    device.current.assign(std::istreambuf_iterator<char>(input), {});
    assert(!device.current.empty());
    device.durable = device.current;
    const auto original = device.current;
    auto workspace = std::make_unique<xjext4::WriteWorkspace>();
    xjext4::Volume ro{};
    assert(ro.mount(read_device, &device, device.current.size()) == 0);
    xjext4::Inode inode = locate(ro, "target");
    auto old_data = read_file(ro, inode.number);
    auto new_data = old_data;
    const std::string mode(argv[1]);
    const bool full = mode.rfind("growth384-", 0) == 0;
    const bool cross_boundary = mode == "growth384-unaligned";
    const unsigned available = mode == "growth384-enospc48" ? 48 :
                               mode == "growth384-enospc8" ? 8 :
                               mode == "growth-enospc" || mode == "growth384-enospc32" ? 32 : 0;
    const bool no_space = available != 0;
    const bool sparse = mode == "sparse-e2big";
    const bool growth = mode == "growth-default" || mode == "growth-cuts" || no_space || full;
    const bool large = mode == "large-cuts" || mode == "large" || mode == "wide-shorts" ||
                       mode == "growth-cuts" || no_space || sparse || full;
    if (large && ro.block_size() == 4096) device.write_limit = 128 * 1024;
    const unsigned offset = (growth || sparse) && !cross_boundary ? 0 : 17;
    const unsigned length = full ? 384 * 1024 : sparse ? 63 * 4096 : growth ? 192 * 1024 :
                            large ? 128 * 1024 - offset : 5003;
    if (sparse) assert(ro.block_size() == 4096 && inode.size == length && !inode.blocks_512 && ro.free_blocks() >= 63);
    if (growth) assert(ro.block_size() == 4096 && old_data.empty() && (!no_space || ro.free_blocks() == available));
    if (large || growth) new_data.resize(offset + length);
    else assert(old_data.size() > offset + length);
    std::vector<uint8_t> payload(length, 0x6d);
    if (growth || sparse)
        for (unsigned i = 0; i < length; i += 4096) payload[i + 4] = uint8_t(i / 4096);
    payload[0] = 0xc0; payload[1] = 0x3b; payload[2] = 0x39; payload[3] = 0x98;
    std::copy(payload.begin(), payload.end(), new_data.begin() + offset);
    const uint64_t timestamp = 1730000000;
    if (mode == "short-writes")
    {
        auto neighbor = locate(ro, "neighbor");
        assert(inode_address(device, inode.number) / ro.block_size() ==
               inode_address(device, neighbor.number) / ro.block_size());
        auto session = std::make_unique<xjext4::WriteSession>();
        xjext4::Performance performance{};
        auto io = interface(device);
        io.performance = &performance;
        assert(session->open(io, *workspace) == 0);
        session->enable_large_writes();
        // Measure only after-state validation. The simulated device copies
        // the full image on each flush and is not a storage benchmark.
        performance = {};
        performance.now = [](void *) -> uint64_t {
            timespec t{};
            assert(!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t));
            return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
        };
        constexpr unsigned writes = 8;
        for (unsigned index = 0; index < writes; ++index)
        {
            xjext4::Size done = 0;
            assert(!session->pwrite(inode.number, index * 64, payload.data(), 64, timestamp, done) && done == 64);
            std::copy_n(payload.data(), 64, old_data.begin() + index * 64);
        }
        assert(performance.validation.calls == writes && performance.transactions_committed == writes);
        assert(performance.flush.calls == 3 * writes);
        assert(read_file(session->view(), inode.number) == old_data);
        std::cout << "64-byte write, adjacent file " << neighbor.size << " bytes, validation CPU "
                  << performance.validation.nanoseconds / writes << " ns/write\n";
        assert(!session->close());
        save(argv[3], device.durable);
        return 0;
    }
    if (mode == "validation-groups")
    {
        auto directory = locate(ro, "modules");
        xjext4::Inode first, last;
        assert(ro.lookup(directory, "lib000.dll", first) == 0 && ro.lookup(directory, "lib255.dll", last) == 0);
        uint32_t per_group = le32(original.data() + 1024 + 0x28);
        assert((first.number - 1) / per_group != (last.number - 1) / per_group);
        auto session = std::make_unique<xjext4::WriteSession>();
        xjext4::Performance performance{};
        auto io = interface(device);
        io.performance = &performance;
        assert(session->open(io, *workspace) == 0);
        xjext4::AttributeUpdate update = {};
        update.mask = xjext4::kAttributeMode;
        update.mode = 0700;
        performance = {};
        assert(session->set_attributes(directory.number, update, timestamp) == 0);
        // Every directory record still needs its own inode. Reading a group
        // descriptor and bitmap per record would cost over 3 * 256 lookups.
        uint64_t reads = performance.cache_hits + performance.cache_misses + performance.cache_bypasses;
        assert(performance.transactions_committed == 1 && reads >= 240 && reads < 512);
        std::cout << "Directory validation with 257 entries used " << reads << " home-cache lookups\n";
        for (const char *name : {"new-a", "new-b"})
        {
            xjext4::Inode created, found;
            assert(session->create(directory.number, name, 0100644, 0, 0, timestamp, created) == 0);
            assert(session->view().lookup(directory, name, found) == 0 && found.number == created.number);
        }
        assert(session->close() == 0);
        save(argv[3], device.durable);

        // Reject a bad bitmap on a group switch and a corrupt child even
        // when its siblings have already supplied a valid group bitmap.
        uint64_t bitmap;
        uint64_t child = inode_address(device, last.number, &bitmap);
        for (uint64_t damage : {bitmap, child + 4})
        {
            device.current = device.durable = original;
            auto failed = std::make_unique<xjext4::WriteSession>();
            assert(failed->open(io, *workspace) == 0);
            device.current[damage] ^= 1;
            workspace->read_cache.reset();
            unsigned before = device.writes;
            assert(failed->set_attributes(directory.number, update, timestamp + 1) < 0);
            assert(device.writes == before && failed->failed());
        }
        std::cout << "checked inode groups, fresh allocations and corruption rejection passed\n";
        return 0;
    }
    int total_calls = 0;
    {
        auto session = std::make_unique<xjext4::WriteSession>();
        xjext4::Performance performance{};
        auto io = interface(device);
        io.performance = &performance;
        assert(session->open(io, *workspace) == 0);
        if (large) session->enable_large_writes();
        xjext4::Size completed = 0;
        int result = session->pwrite(inode.number, offset, payload.data(), payload.size(), timestamp, completed);
        if (no_space)
        {
            // Failed larger attempts must unwind completely. Exactly one
            // smaller transaction fits, then the remaining append fails.
            assert(result == -ENOSPC && !session->failed() && completed == available * 4096);
            assert(session->view().free_blocks() == 0);
            new_data.resize(completed);
        }
        else assert(result == 0 && completed == length);
        assert(read_file(session->view(), inode.number) == new_data);
        if (growth)
        {
            // An empty file in one group needs four metadata blocks in
            // addition to its data (inode, bitmap, descriptor and superblock).
            const unsigned blocks = no_space ? available : full ? 96 : large ? 48 : 8;
            assert(performance.transactions_committed == (cross_boundary ? 2U : large ? 1U : 6U));
            assert(performance.peak_transaction_blocks == blocks + 4);
            assert(performance.payload_bytes_committed == completed);
        }
        if (large)
        {
            // The wider bound applies only to regular file data. Offline
            // creation batches still require an explicit importer session.
            uint32_t created;
            assert(session->create_small_files(workspace->small_files, 1, timestamp, &created) == -EOPNOTSUPP);
            if (ro.block_size() == 4096)
            {
                assert(performance.transactions_committed == (sparse || cross_boundary ? 2U : 1U));
                if (sparse)
                {
                    // A 63-block overwrite fits the initial data bound, but allocating
                    // every hole needs four metadata blocks too. Retry E2BIG as 32 + 31.
                    assert(performance.peak_transaction_blocks == 32 + 4);
                    assert(performance.payload_bytes_committed == length);
                    assert(session->view().free_blocks() == ro.free_blocks() - 63);
                }
                if (available != 8) assert(performance.peak_transaction_blocks > xjext4::Journal::kMaximumUpdates);
                assert(performance.peak_transaction_blocks <= (full ? xjext4::Journal::kGrowthUpdates :
                                                                      xjext4::Journal::kExtendedUpdates));
                if (mode == "wide-shorts")
                {
                    // Two gathered log writes (including both blank slots),
                    // anchor, commit and two home writes. Slot 1 is already blank.
                    assert(performance.peak_transaction_blocks == 33 && performance.flush.calls == 3);
                    assert(performance.device_write_calls == 6 && device.wide_offsets.size() == 2);
                }
            }
            else
            {
                assert(performance.transactions_committed > 1);
                assert(performance.peak_transaction_blocks <= xjext4::Journal::kMaximumUpdates);
            }
        }
        assert(session->sync() == 0 && session->close() == 0);
        total_calls = device.calls;
    }
    if (mode == "wide-shorts")
    {
        const auto requests = device.wide_offsets;
        for (unsigned i = 0; i < requests.size(); ++i)
        {
            // Persist a torn last block of the first large log request, then
            // of the home checkpoint. Only the latter has a durable commit.
            device.current = device.durable = original;
            device.through = true;
            device.write_limit = 128 * 1024;
            device.short_offset = requests[i];
            device.short_bytes = 31 * 4096 + 511;
            device.short_written = false;
            auto writer = std::make_unique<xjext4::WriteSession>();
            assert(writer->open(interface(device), *workspace) == 0);
            writer->enable_large_writes();
            xjext4::Size completed = 0;
            assert(writer->pwrite(inode.number, offset, payload.data(), length, timestamp, completed) == -EIO);
            assert(device.short_written && !completed && writer->failed());
            int stopped = device.calls;
            assert(writer->sync() == -EIO && writer->close() == -EIO && device.calls == stopped);
            writer.reset();
            device.current = device.durable;
            device.short_offset = ~uint64_t(0);
            device.write_limit = 64 * 1024;
            auto recovery = std::make_unique<xjext4::WriteSession>();
            assert(recovery->open(interface(device), *workspace) == 0);
            assert(read_file(recovery->view(), inode.number) == (i ? new_data : old_data));
            assert(recovery->close() == 0);
        }
        save(argv[3], device.durable);
        std::cout << "128 KiB log and checkpoint short writes recovered with 64 KiB limit\n";
        return 0;
    }
    if (mode == "normal" || mode == "large" || mode == "growth-default" || no_space || sparse || cross_boundary)
    {
        save(argv[3], device.durable);
        std::cout << "bounded journaled overwrite verified\n";
        return 0;
    }
    if (mode == "cache")
    {
        auto session = std::make_unique<xjext4::WriteSession>();
        assert(session->open(interface(device), *workspace) == 0);
        assert(read_file(session->view(), inode.number) == new_data);
        unsigned before = device.reads;
        for (unsigned i = 0; i < 50; ++i) assert(read_file(session->view(), inode.number) == new_data);
        assert(device.reads == before);
        xjext4::Size completed;
        assert(session->pwrite(inode.number, 0, old_data.data(), old_data.size(), timestamp + 1, completed) == 0);
        assert(completed == old_data.size() && read_file(session->view(), inode.number) == old_data);
        before = device.reads;
        for (unsigned i = 0; i < 100; ++i)
        {
            assert(session->pwrite(inode.number, i, old_data.data() + i, 1, timestamp + 2, completed) == 0);
            assert(completed == 1 && read_file(session->view(), inode.number) == old_data);
        }
        assert(device.reads == before);
        assert(session->close() == 0);
        save(argv[3], device.durable);
        // A cold read error must poison even warm cache reads and all subsequent
        // writes. Use a newly attached large file view of a cold physical block.
        auto failed = std::make_unique<xjext4::WriteSession>();
        assert(failed->open(interface(device), *workspace) == 0);
        assert(read_file(failed->view(), inode.number) == old_data);
        xjext4::Inode cold = {};
        cold.mode = 0100644;
        cold.size = ro.block_size();
        uint32_t last_block = uint32_t(device.current.size() / ro.block_size() - 1);
        for (unsigned i = 0; i < 4; ++i) cold.block_map[i] = uint8_t(last_block >> (8 * i));
        std::vector<uint8_t> output(ro.block_size());
        device.fail_reads = true;
        assert(failed->view().read(cold, 0, output.data(), output.size(), completed) == -EIO && failed->failed());
        before = device.reads;
        xjext4::Inode warm;
        assert(failed->view().read_inode(inode.number, warm) == -EIO && device.reads == before);
        assert(failed->pwrite(inode.number, 0, old_data.data(), 1, timestamp, completed) == -EIO && !completed);
        std::cout << "50 warm file reads: zero device I/O; "
                     "100 small overwrites: zero device reads; "
                     "checkpoint invalidation and read-failure quarantine passed\n";
        return 0;
    }
    if (mode == "unsupported-flush")
    {
        device.current = device.durable = original;
        device.calls = 0;
        device.writes = 0;
        device.reject_flush = true;
        auto session = std::make_unique<xjext4::WriteSession>();
        assert(session->open(interface(device), *workspace) == -EIO && session->failed());
        assert(!device.writes && device.current == original && device.durable == original);
        const int stopped = device.calls;
        xjext4::Size completed = 99;
        assert(session->pwrite(inode.number, offset, payload.data(), length, timestamp, completed) < 0 && !completed);
        assert(session->sync() < 0 && session->close() < 0);
        assert(session->open(interface(device), *workspace) == -EBUSY);
        assert(stopped == device.calls && !device.writes && device.current == original);
        save(argv[3], device.durable);
        std::cout << "unsupported flush rejects clean open with zero writes and latched failure\n";
        return 0;
    }
    if (mode == "cuts" || mode == "large-cuts" || mode == "growth-cuts" || mode == "growth384-cuts")
    {
        for (bool through : {false, true})
        {
            for (int cut = 0; cut < total_calls; ++cut)
            {
                device.current = device.durable = original;
                device.calls = 0;
                device.cut = cut;
                device.through = through;
                if (large) device.write_limit = 128 * 1024;
                auto session = std::make_unique<xjext4::WriteSession>();
                int error = session->open(interface(device), *workspace);
                if (!error && large) session->enable_large_writes();
                xjext4::Size completed = 0;
                if (!error) error = session->pwrite(inode.number, offset, payload.data(), length, timestamp, completed);
                if (!error) error = session->sync();
                if (!error) error = session->close();
                assert(error < 0);
                if (session->failed())
                {
                    int stopped = device.calls;
                    assert(session->pwrite(inode.number, offset, payload.data(), length, timestamp, completed) < 0);
                    assert(session->close() < 0 && stopped == device.calls);
                }
                device.current = device.durable;
                device.calls = 0;
                device.cut = -1;
                device.write_limit = 64 * 1024;
                auto recovery = std::make_unique<xjext4::WriteSession>();
                assert(recovery->open(interface(device), *workspace) == 0);
                const auto content = read_file(recovery->view(), inode.number);
                assert(content == old_data || content == new_data);
                xjext4::Inode updated;
                assert(recovery->view().read_inode(inode.number, updated) == 0);
                assert(updated.mtime == (content == new_data ? timestamp : inode.mtime));
                assert(recovery->close() == 0);
                assert(ro.mount(read_device, &device, device.current.size()) == 0);
            }
        }
        save(argv[3], device.durable);
        std::cout << "all write/flush crash prefixes and failure latches verified\n";
        return 0;
    }
    if (mode == "reject")
    {
        device.current = device.durable = original;
        device.calls = 0;
        auto session = std::make_unique<xjext4::WriteSession>();
        assert(session->open(interface(device), *workspace) == 0);
        int before = device.calls;
        xjext4::Size done = 99;
        assert(session->pwrite(inode.number, (1ULL << 32) * ro.block_size(), payload.data(), 1, timestamp, done) == -EFBIG && !done);
        assert(session->pwrite(inode.number, 0, payload.data(), 1, 0x380000000ULL, done) == -EOVERFLOW);
        assert(session->pwrite(2, 0, payload.data(), 1, timestamp, done) < 0);
        assert(device.calls == before);
        assert(session->close() == 0);
        save(argv[3], device.durable);
        std::cout << "unsupported mutation requests cause no transaction writes\n";
        return 0;
    }
    if (mode == "short-inode")
    {
        // Stop inside timestamps, the low checksum, and the high checksum.
        // The complete, durable log must repair each torn inode-table image.
        const uint32_t block_size = ro.block_size();
        const uint64_t address = inode_address(device, inode.number);
        for (unsigned prefix : {0x14U, 0x7dU, 0x83U})
        {
            device.current = device.durable = original;
            device.calls = 0;
            device.cut = -1;
            device.through = true;
            device.short_offset = address / block_size * block_size;
            device.short_bytes = address % block_size + prefix;
            device.short_written = false;
            auto session = std::make_unique<xjext4::WriteSession>();
            assert(session->open(interface(device), *workspace) == 0);
            xjext4::Size completed = 0;
            assert(session->pwrite(inode.number, offset, payload.data(), length, timestamp, completed) == -EIO);
            assert(device.short_written && session->failed() && !completed);
            xjext4::Inode torn;
            assert(ro.read_inode(inode.number, torn) == -EUCLEAN);
            device.current = device.durable;
            device.short_offset = ~uint64_t(0);
            auto recovery = std::make_unique<xjext4::WriteSession>();
            assert(recovery->open(interface(device), *workspace) == 0);
            assert(read_file(recovery->view(), inode.number) == new_data);
            assert(recovery->view().read_inode(inode.number, torn) == 0 && torn.mtime == timestamp);
            assert(recovery->close() == 0);
            assert(ro.mount(read_device, &device, device.current.size()) == 0);
        }
        save(argv[3], device.durable);
        std::cout << "torn home inode checksum repaired from committed log\n";
        return 0;
    }
    return 64;
}
