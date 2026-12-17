// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/driver/fs/ext4/journal.h"
#include "../OpenXJ380/driver/fs/ext4/io_cache.h"
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

using Bytes = std::vector<uint8_t>;
constexpr uint32_t kMagic = 0xc03b3998;

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

static void put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(value >> (24 - i * 8));
}

static uint32_t crc32c(const uint8_t *bytes, unsigned length, uint32_t value = 0xffffffffU)
{
    while (length--)
    {
        value ^= *bytes++;
        for (unsigned bit = 0; bit < 8; ++bit) value = (value >> 1) ^ ((value & 1) ? 0x82f63b78U : 0);
    }
    return value;
}

struct Snapshot
{
    Bytes all_writes;
    Bytes flushed;
};

struct MemoryDisk
{
    static constexpr uint32_t block_size = 1024;
    static constexpr uint32_t first = 128;
    static constexpr uint32_t length = 64;
    Bytes live = Bytes(512 * block_size);
    Bytes durable = live;
    std::vector<Snapshot> snapshots;
    unsigned operation = 0;
    int fail_at = -1;
    bool persist_failed = false;
    bool fragment = false;
    bool alias = false;
    bool high = false;
    bool read_error = false;
    int fail_read_at = -1;
    unsigned read_operations = 0;
    uint64_t rejected_target = ~uint64_t(0);
    unsigned validations = 0;
    bool validated_magic = false;
    unsigned transaction_validations = 0;
    bool read_error_during_transaction = false;
    unsigned write_calls = 0, flush_calls = 0, largest_write = 0;
    bool batch = false;
    uint32_t failed_mask = 0xffffffffU;

    uint8_t *block(uint64_t number)
    {
        if (high && number >= (1ULL << 32)) number -= 1ULL << 32;
        return number < 512 ? live.data() + number * block_size : nullptr;
    }

    static bool read(void *opaque, uint64_t number, void *output, uint32_t size)
    {
        auto &disk = *static_cast<MemoryDisk *>(opaque);
        bool fail = int(disk.read_operations++) == disk.fail_read_at;
        if (fail || disk.read_error || size != block_size || !disk.block(number)) return false;
        std::memcpy(output, disk.block(number), size);
        return true;
    }

    bool boundary(bool flush)
    {
        bool fail = int(operation++) == fail_at;
        if (flush && (!fail || persist_failed)) durable = live;
        snapshots.push_back({live, durable});
        return !fail;
    }

    static bool write(void *opaque, uint64_t number, const void *input, uint32_t size)
    {
        auto &disk = *static_cast<MemoryDisk *>(opaque);
        if (!size || size % block_size || (!disk.batch && size != block_size) ||
            !disk.block(number) || !disk.block(number + size / block_size - 1)) return false;
        ++disk.write_calls;
        if (size > disk.largest_write) disk.largest_write = size;
        bool fail = int(disk.operation) == disk.fail_at;
        for (unsigned i = 0; i < size / block_size; ++i)
        {
            if (!fail || (disk.persist_failed && (disk.failed_mask & (1U << i))))
                std::memcpy(disk.block(number + i), static_cast<const uint8_t *>(input) + i * block_size, block_size);
            // Successful multi-block requests can also lose power between any
            // constituent blocks. Preserve those states before the next flush.
            if (size > block_size) disk.snapshots.push_back({disk.live, disk.durable});
        }
        return disk.boundary(false);
    }

    static bool flush(void *opaque)
    {
        auto &disk = *static_cast<MemoryDisk *>(opaque);
        ++disk.flush_calls;
        return disk.boundary(true);
    }

    static bool map(void *opaque, uint32_t logical, uint64_t &physical)
    {
        auto &disk = *static_cast<MemoryDisk *>(opaque);
        physical = first + logical;
        if (disk.fragment && logical == 7) physical += length;
        if (disk.alias && logical == 7) ++physical;
        return logical < length;
    }

    static bool validate(void *opaque, uint64_t target, const void *after)
    {
        auto &disk = *static_cast<MemoryDisk *>(opaque);
        ++disk.validations;
        if (target == 7 && be32(static_cast<const uint8_t *>(after)) == kMagic) disk.validated_magic = true;
        return target != disk.rejected_target;
    }

    static bool validate_transaction(void *opaque, const xjext4::JournalTransaction &transaction)
    {
        auto &disk = *static_cast<MemoryDisk *>(opaque);
        ++disk.transaction_validations;
        if (transaction.count != 2 || transaction.block_size != block_size ||
            transaction.blocks[0] != 7 || transaction.blocks[1] != 9) return false;
        uint8_t first_image[block_size], second_image[block_size];
        assert(!transaction.read(transaction.context, transaction.count, first_image));
        assert(!transaction.read(transaction.context, 0, nullptr));
        if (disk.read_error_during_transaction) disk.read_error = true;
        // The policy needs both related images and intentionally requests them
        // out of order. A per-block callback cannot enforce this relationship.
        if (!transaction.read(transaction.context, 1, second_image) ||
            !transaction.read(transaction.context, 0, first_image)) return false;
        disk.validated_magic = be32(first_image) == kMagic;
        return disk.validated_magic && first_image[4] == 0x77 && second_image[0] == first_image[4] + 0x11;
    }

    xjext4::JournalDevice device()
    {
        xjext4::JournalDevice result = {this, read, write, flush, map,
            high ? (1ULL << 32) + 512 : 512, uint64_t(length) * block_size, block_size, length,
            {}, nullptr, nullptr, nullptr, 0, 0, nullptr, false};
        for (unsigned i = 0; i < 16; ++i) result.uuid[i] = uint8_t(31 + i);
        return result;
    }

    void initialize(bool wide = false, uint32_t sequence = 1, unsigned checksum_version = 0)
    {
        auto *super = block(first);
        put32(super, kMagic);
        put32(super + 4, 4);
        put32(super + 12, block_size);
        put32(super + 16, length);
        put32(super + 20, 1);
        put32(super + 24, sequence);
        put32(super + 40, (wide ? 3 : 1) | (checksum_version == 2 ? 8 : checksum_version == 3 ? 16 : 0));
        auto parameters = device();
        std::memcpy(super + 48, parameters.uuid, 16);
        put32(super + 64, 1);
        if (checksum_version)
        {
            super[0x50] = 4;
            put32(super + 0xfc, crc32c(super, block_size));
        }
        std::memset(block(7), 0x11, block_size);
        std::memset(block(9), 0x22, block_size);
        durable = live;
    }
};

static Bytes value(unsigned byte)
{
    return Bytes(MemoryDisk::block_size, uint8_t(byte));
}

static void deferred_clear_test()
{
    // Crossing a sequence epoch forgets older slots, while the most recent
    // header remains a valid stop record even across TID wrap.
    for (uint32_t boundary : {0x3fffffffU, 0x7fffffffU, 0xffffffffU})
    {
        MemoryDisk disk;
        disk.initialize(true, boundary - 1, 3);
        auto parameters = disk.device();
        parameters.defer_checkpoint_clear = true;
        xjext4::Journal journal{};
        Bytes bytes = value(0x47);
        xjext4::BlockUpdate updates[] = {{7, bytes.data()}, {9, bytes.data()}};
        assert(journal.open(parameters) == 0);
        assert(journal.commit(updates, 2) == 0 && journal.commit(updates, 1) == 0);
        assert(journal.sequence() == boundary + 1U);
        disk.flush_calls = 0;
        assert(journal.commit(updates, 2) == 0 && disk.flush_calls == 5);
    }
    {
        // A full log with no terminator cannot be scanned after power loss.
        // Reject only the oversized commit, before writing its anchor.
        MemoryDisk small;
        small.initialize();
        constexpr unsigned capacity = xjext4::Journal::kMaximumUpdates;
        put32(small.block(MemoryDisk::first) + 20, MemoryDisk::length - capacity - 2);
        small.durable = small.live;
        auto parameters = small.device();
        parameters.defer_checkpoint_clear = true;
        xjext4::Journal journal{};
        assert(journal.open(parameters) == 0);
        Bytes bytes = value(0x42);
        xjext4::BlockUpdate updates[capacity];
        for (unsigned i = 0; i < capacity; ++i) updates[i] = {7 + i, bytes.data()};
        assert(journal.commit(updates, capacity) == -E2BIG && !small.operation && journal.usable());
        assert(journal.commit(updates, capacity - 1) == 0);
        assert(journal.commit(updates, capacity - 1) == 0);
        xjext4::Journal recovered{};
        bool replayed = false;
        assert(recovered.open(parameters) == 0 && recovered.recover(replayed) == 0 && replayed);
    }
    const uint64_t targets[] = {7, 9, 11};
    // The second descriptor wraps to TID zero with the preceding commit
    // still in its slot. Shorter transactions must invalidate their own slot.
    // The final two-image commit reuses its older header after one shorter
    // transaction. Exercise every write and flush failure on this path too.
    constexpr unsigned lengths[] = {3, 3, 2, 1, 2};
    unsigned states = 0;
    for (unsigned version : {0U, 2U, 3U})
    {
        for (bool wide : {false, true})
        {
            MemoryDisk clean;
            clean.initialize(wide, 0xffffffffU, version);
            const Bytes initial = clean.live;
            std::vector<Bytes> expected = {value(0x11), value(0x22), value(0)};
            std::vector<std::vector<Bytes>> images;
            for (unsigned round = 0; round < sizeof(lengths) / sizeof(lengths[0]); ++round)
            {
                images.push_back({value(0x40 + round), value(0x60 + round), value(0x80 + round)});
                put32(images.back()[0].data(), kMagic);
            }
            auto matches = [&](MemoryDisk &disk, const std::vector<Bytes> &values) {
                for (unsigned i = 0; i < 3; ++i)
                    if (std::memcmp(disk.block(targets[i]), values[i].data(), values[i].size())) return false;
                return true;
            };
            auto check = [&](const Bytes &snapshot, const std::vector<Bytes> &before,
                             const std::vector<Bytes> &after) {
                MemoryDisk disk;
                disk.live = disk.durable = snapshot;
                xjext4::Journal recovered{};
                assert(recovered.open(disk.device()) == 0);
                bool replayed;
                assert(recovered.recover(replayed) == 0);
                assert(matches(disk, before) || matches(disk, after));
                assert(!recovered.has_pending());
                Bytes stable = disk.live;
                assert(recovered.recover(replayed) == 0 && !replayed && stable == disk.live);
                ++states;
            };
            auto commit = [&](xjext4::Journal &journal, unsigned round) {
                xjext4::BlockUpdate updates[3];
                for (unsigned i = 0; i < 3; ++i) updates[i] = {targets[i], images[round][i].data()};
                return journal.commit(updates, lengths[round]);
            };
            auto parameters = clean.device();
            parameters.defer_checkpoint_clear = true;
            xjext4::Journal journal{};
            assert(journal.open(parameters) == 0);
            for (unsigned round = 0; round < images.size(); ++round)
            {
                auto before = expected;
                for (unsigned i = 0; i < lengths[round]; ++i) expected[i] = images[round][i];
                clean.snapshots.clear();
                clean.operation = clean.flush_calls = clean.write_calls = 0;
                assert(commit(journal, round) == 0);
                const bool reuse = round == 1 || round == 4;
                assert(clean.flush_calls == (reuse ? 4U : 5U) && !journal.has_pending());
                assert(clean.write_calls == 2 * lengths[round] + (reuse ? 3U : 4U));
                assert(journal.sequence() == round);
                assert(be32(clean.block(MemoryDisk::first) + 28) == 1);
                assert(matches(clean, expected) && clean.live == clean.durable);
                for (const auto &snapshot : clean.snapshots)
                {
                    check(snapshot.all_writes, before, expected);
                    check(snapshot.flushed, before, expected);
                }
                const unsigned operations = clean.operation;
                for (unsigned cut = 0; cut < operations + 2; ++cut)
                {
                    for (bool persisted : {false, true})
                    {
                        MemoryDisk disk;
                        disk.live = disk.durable = initial;
                        auto io = disk.device();
                        io.defer_checkpoint_clear = true;
                        xjext4::Journal failed{};
                        assert(failed.open(io) == 0);
                        unsigned preceding = cut < operations ? round : round + 1;
                        for (unsigned i = 0; i < preceding; ++i) assert(commit(failed, i) == 0);
                        disk.operation = 0;
                        disk.snapshots.clear();
                        disk.fail_at = int(cut < operations ? cut : cut - operations);
                        disk.persist_failed = persisted;
                        int result = cut < operations ? commit(failed, round) : failed.sync();
                        assert(result == -EIO && failed.failed());
                        unsigned stopped = disk.operation;
                        assert(commit(failed, round) == -EIO && failed.sync() == -EIO && disk.operation == stopped);
                        check(disk.live, cut < operations ? before : expected, expected);
                        check(disk.durable, cut < operations ? before : expected, expected);
                    }
                }
                if (version)
                {
                    MemoryDisk corrupt;
                    corrupt.live = corrupt.durable = clean.durable;
                    corrupt.block(MemoryDisk::first + 2)[100] ^= 1;
                    xjext4::Journal recovery{};
                    assert(recovery.open(corrupt.device()) == 0);
                    Bytes unchanged = corrupt.live;
                    bool replayed;
                    assert(recovery.recover(replayed) == -EUCLEAN && !corrupt.operation);
                    assert(corrupt.live == unchanged && matches(corrupt, expected));
                }
            }
            clean.flush_calls = 0;
            assert(commit(journal, 0) == 0 && clean.flush_calls == 4); // Slot three survived 2, 1, 2.
            clean.flush_calls = 0;
            assert(commit(journal, 3) == 0 && clean.flush_calls == 5);
            clean.flush_calls = 0;
            assert(commit(journal, 2) == 0 && clean.flush_calls == 5); // Slot two was overwritten by image three.
            clean.flush_calls = 0;
            assert(commit(journal, 0) == 0 && clean.flush_calls == 4);
            const unsigned writes = clean.write_calls, flushes = clean.flush_calls;
            assert(journal.sync() == 0 && clean.write_calls == writes + 1 && clean.flush_calls == flushes + 1);
            assert(be32(clean.block(MemoryDisk::first) + 28) == 0 && clean.live == clean.durable);
            assert(journal.sync() == 0 && clean.write_calls == writes + 1 && clean.flush_calls == flushes + 2);
            clean.flush_calls = 0;
            assert(commit(journal, 1) == 0 && clean.flush_calls == 5); // Same length, but sync cleared the anchor.
        }
    }
    std::cout << "deferred clear: five commit barriers, four on equal-length reuse; sequence wrap, "
                 "acknowledged homes, sync failures, corruption and " << states << " crash states passed\n";
}

static void assert_atomic_recovery(const Bytes &snapshot, const Bytes &old_a, const Bytes &old_b,
                                   const Bytes &new_a, const Bytes &new_b)
{
    MemoryDisk disk;
    disk.live = disk.durable = snapshot;
    xjext4::Journal journal;
    assert(journal.open(disk.device()) == 0);
    bool replayed = false;
    int error = journal.recover(replayed);
    assert(error == 0);
    bool old = std::memcmp(disk.block(7), old_a.data(), old_a.size()) == 0 &&
               std::memcmp(disk.block(9), old_b.data(), old_b.size()) == 0;
    bool updated = std::memcmp(disk.block(7), new_a.data(), new_a.size()) == 0 &&
                   std::memcmp(disk.block(9), new_b.data(), new_b.size()) == 0;
    assert(old || updated);
    assert(!journal.has_pending());
    auto after = disk.live;
    assert(journal.recover(replayed) == 0 && !replayed && after == disk.live);
}

static void checksum_fault_tests()
{
    Bytes old_a = value(0x11), old_b = value(0x22), new_a = value(0x77), new_b = value(0x88);
    put32(new_a.data(), kMagic);
    xjext4::BlockUpdate updates[] = {{7, new_a.data()}, {9, new_b.data()}};
    for (unsigned version : {2U, 3U})
    {
        for (bool wide : {false, true})
        {
            MemoryDisk clean;
            clean.initialize(wide, 0xffffffffU, version);
            Bytes initial = clean.live, pending;
            xjext4::Journal journal;
            assert(journal.open(clean.device()) == 0 && journal.commit(updates, 2) == 0 && journal.sequence() == 0);
            for (const auto &snapshot : clean.snapshots)
            {
                assert_atomic_recovery(snapshot.all_writes, old_a, old_b, new_a, new_b);
                assert_atomic_recovery(snapshot.flushed, old_a, old_b, new_a, new_b);
                const uint8_t *super = snapshot.all_writes.data() + MemoryDisk::first * MemoryDisk::block_size;
                const uint8_t *commit = super + 4 * MemoryDisk::block_size;
                const uint8_t *home = snapshot.all_writes.data() + 7 * MemoryDisk::block_size;
                if (pending.empty() && be32(super + 28) == 1 && be32(commit) == kMagic && be32(commit + 4) == 2 &&
                    !std::memcmp(home, old_a.data(), old_a.size())) pending = snapshot.all_writes;
            }
            assert(!pending.empty());
            for (unsigned cut = 0; cut < clean.operation; ++cut)
            {
                for (bool persisted : {false, true})
                {
                    MemoryDisk failed;
                    failed.live = failed.durable = initial;
                    failed.fail_at = int(cut);
                    failed.persist_failed = persisted;
                    xjext4::Journal instance;
                    assert(instance.open(failed.device()) == 0 && instance.commit(updates, 2) == -EIO);
                    assert(instance.failed());
                    assert_atomic_recovery(failed.live, old_a, old_b, new_a, new_b);
                    assert_atomic_recovery(failed.durable, old_a, old_b, new_a, new_b);
                }
            }
            MemoryDisk recovered;
            recovered.live = recovered.durable = pending;
            bool replayed;
            xjext4::Journal recovery;
            assert(recovery.open(recovered.device()) == 0 && recovery.recover(replayed) == 0 && replayed);
            for (unsigned cut = 0; cut < recovered.read_operations; ++cut)
            {
                MemoryDisk failed;
                failed.live = failed.durable = pending;
                failed.fail_read_at = int(cut);
                xjext4::Journal instance;
                int result = instance.open(failed.device());
                if (!result) result = instance.recover(replayed);
                assert(result == -EIO && instance.failed());
                assert_atomic_recovery(failed.live, old_a, old_b, new_a, new_b);
                assert_atomic_recovery(failed.durable, old_a, old_b, new_a, new_b);
            }
            for (unsigned cut = 0; cut < recovered.operation; ++cut)
            {
                for (bool persisted : {false, true})
                {
                    MemoryDisk failed;
                    failed.live = failed.durable = pending;
                    failed.fail_at = int(cut);
                    failed.persist_failed = persisted;
                    xjext4::Journal instance;
                    assert(instance.open(failed.device()) == 0 && instance.recover(replayed) == -EIO);
                    assert(instance.failed());
                    assert_atomic_recovery(failed.live, old_a, old_b, new_a, new_b);
                    assert_atomic_recovery(failed.durable, old_a, old_b, new_a, new_b);
                }
            }
        }
    }
}

static void cache_test()
{
    struct Disk
    {
        Bytes bytes = Bytes(260 * 4096 + 3);
        unsigned reads = 0;
        bool fail = false;
        static bool read(void *opaque, uint64_t offset, void *out, xjext4::Size length)
        {
            auto &disk = *static_cast<Disk *>(opaque);
            ++disk.reads;
            assert(offset <= disk.bytes.size() && length <= disk.bytes.size() - offset);
            if (disk.fail) { std::memset(out, 0xee, length / 2); return false; }
            std::memcpy(out, disk.bytes.data() + offset, length);
            return true;
        }
    } disk;
    auto cache = std::make_unique<xjext4::ReadCache>();
    for (uint32_t size : {1024U, 2048U, 4096U})
    {
        cache->reset();
        for (unsigned i = 0; i < disk.bytes.size(); ++i) disk.bytes[i] = uint8_t(i / size);
        uint8_t output[8192];
        auto read = [&](uint64_t offset, unsigned length = 1)
        {
            return cache->read(Disk::read, &disk, disk.bytes.size(), size, offset, output, length);
        };
        // Colliding hints are only shortcuts. A cold slot may be reused by
        // another block while a hint still holds its old index.
        assert(cache->bucket(0) == cache->bucket(257));
        assert(read(0) && output[0] == 0);
        assert(read(257 * size) && output[0] == 1);
        unsigned warmed = disk.reads;
        for (unsigned repeat = 0; repeat < 8; ++repeat)
        {
            assert(read(0) && output[0] == 0);
            assert(read(257 * size) && output[0] == 1);
        }
        assert(disk.reads == warmed && cache->used == 2);
        cache->invalidate(257 * size, size, size);
        assert(cache->used == 1 && read(2 * size) && output[0] == 2);
        assert(read(257 * size) && output[0] == 1 && disk.reads == warmed + 2);
        assert(read(0) && output[0] == 0 && disk.reads == warmed + 2);
        cache->reset();
        assert(!cache->used);
        unsigned before = disk.reads;
        assert(read(3 * size + 17, 10) && output[0] == 3 && disk.reads == before + 1);
        output[0] = 99;
        assert(read(3 * size + 1) && output[0] == 3 && disk.reads == before + 1);
        for (unsigned i = 0; i < 500; ++i)
        {
            assert(read(size) && read(2 * size) && read(3 * size));
            before = disk.reads;
            cache->invalidate(2 * size - 1, 2, size);
            assert(read(3 * size) && disk.reads == before);
            assert(read(size) && read(2 * size) && disk.reads == before + 2);
        }
        cache->reset();
        for (unsigned i = 0; i < xjext4::ReadCache::kEntries; ++i) assert(read(i * size));
        before = disk.reads;
        assert(read(0) && read(xjext4::ReadCache::kEntries * size) && read(0) && disk.reads == before + 1);
        assert(read(size) && disk.reads == before + 2); // Actual LRU eviction, not FIFO.
        bool ranks[xjext4::ReadCache::kEntries + 1] = {};
        for (unsigned i = 0; i < xjext4::ReadCache::kEntries; ++i)
        {
            assert(cache->rank[i] && cache->rank[i] <= xjext4::ReadCache::kEntries && !ranks[cache->rank[i]]);
            assert(cache->order[cache->rank[i]] == i);
            ranks[cache->rank[i]] = true;
        }
        before = disk.reads;
        assert(read(size - 1, size + 2) && disk.reads == before + 1); // One direct I/O.
        assert(read(disk.bytes.size() - 2, 2) && disk.reads == before + 2); // Partial final block.
        before = disk.reads;
        assert(!read(disk.bytes.size() - 2, 3) && disk.reads == before);
        assert(cache->read(Disk::read, &disk, disk.bytes.size(), size, disk.bytes.size(), nullptr, 0));
        disk.fail = true;
        cache->invalidate(40 * size, size, size);
        assert(!read(40 * size));
        disk.fail = false;
        before = disk.reads;
        assert(read(40 * size) && output[0] == 40 && disk.reads == before + 1);

        // Completed backend writes may seed clean blocks without a read.
        // Cover a gathered write, owned copies, invalidation on failure and
        // incomplete writes that cannot safely populate a complete cache slot.
        cache->reset();
        Bytes written(3 * size);
        for (unsigned i = 0; i < written.size(); ++i) written[i] = uint8_t(0xc0 + i / size);
        cache->invalidate(12 * size, written.size(), size);
        std::memcpy(disk.bytes.data() + 12 * size, written.data(), written.size());
        cache->complete_write(12 * size, written.data(), written.size(), size);
        std::fill(written.begin(), written.end(), 0xee);
        before = disk.reads;
        for (unsigned i = 0; i < 3; ++i)
            assert(read((12 + i) * size, size) && output[0] == 0xc0 + i && disk.reads == before);
        // An attempted write always invalidates first, including a backend
        // that corrupts half its range and then reports failure.
        cache->invalidate(13 * size, size, size);
        std::memset(disk.bytes.data() + 13 * size, 0x7a, size / 2);
        assert(read(13 * size, size) && output[0] == 0x7a && disk.reads == before + 1);
        before = disk.reads;
        cache->invalidate(15 * size, size, size);
        cache->complete_write(15 * size, written.data(), size - 1, size);
        assert(read(15 * size) && disk.reads == before + 1);
        before = disk.reads;
        cache->invalidate(16 * size, size, size);
        cache->complete_write(16 * size + 1, written.data(), size, size);
        assert(read(16 * size) && disk.reads == before + 1);
    }
    // The root volume also retains clean, page-sized reads across transaction
    // cache evictions. A short request must neither fill nor split a page.
    using Pages = xjext4::MountReadCache;
    auto pages = std::make_unique<Pages>();
    pages->reset();
    constexpr unsigned size = Pages::kBytes;
    uint8_t copy[2 * size];
    auto get = [&](uint64_t offset, unsigned length = Pages::kBytes)
    {
        return pages->read(Disk::read, &disk, offset, copy, length);
    };
    disk.reads = 0;
    assert(get(0, size / 2) && get(1) && get(0, 2 * size) && disk.reads == 3);
    assert(get(0) && get(size) && disk.reads == 5);
    copy[0] = 99;
    assert(get(size) && copy[0] == 1 && disk.reads == 5);
    pages->invalidate(size - 1, 2);
    disk.bytes[size - 1] = 17;
    disk.bytes[size] = 23;
    assert(get(0) && copy[size - 1] == 17 && get(size) && copy[0] == 23 && disk.reads == 7);

    // A colliding read that fails halfway must leave the old copy intact.
    unsigned collision = 1;
    while (Pages::slot(collision) != Pages::slot(0)) ++collision;
    disk.bytes.resize((collision + 1) * size, 77);
    disk.fail = true;
    assert(!get(collision * size) && get(0) && copy[size - 1] == 17 && disk.reads == 8);
    disk.fail = false;
    assert(get(collision * size) && copy[0] == 77 && disk.reads == 9);
    pages->invalidate(0, size);
    assert(get(collision * size) && copy[0] == 77 && disk.reads == 9);
    assert(get(0) && copy[size - 1] == 17 && disk.reads == 10);
    pages->invalidate(UINT64_MAX, 2);
    assert(get(0) && disk.reads == 11);
    std::cout << "clean cache: hits, LRU, partial invalidation, failed fills and bounded direct I/O passed\n";
}

static void descriptor_batch_test()
{
    auto workspace = std::make_unique<xjext4::JournalWorkspace>();
    Bytes first = value(0x77), second = value(0x88), newer = value(0x99);
    put32(first.data(), kMagic);
    xjext4::BlockUpdate updates[] = {{7, first.data()}, {9, second.data()}};
    for (unsigned version : {0U, 2U, 3U})
    {
        Bytes baseline;
        for (unsigned limit : {1U, 2U, 3U})
        {
            MemoryDisk disk;
            disk.initialize(true, 0xffffffffU, version);
            disk.batch = limit > 1;
            xjext4::Performance metrics{};
            auto parameters = disk.device();
            parameters.workspace = workspace.get();
            parameters.maximum_transfer_blocks = limit;
            parameters.defer_checkpoint_clear = true;
            parameters.performance = &metrics;
            xjext4::Journal journal{};
            assert(journal.open(parameters) == 0 && journal.commit(updates, 2) == 0);
            // Two nonadjacent home blocks isolate the effect of gathering
            // the descriptor with its two images into a single log request.
            assert(disk.write_calls == 5 + (3 + limit - 1) / limit && disk.flush_calls == 5);
            assert(metrics.device_write_calls == disk.write_calls && metrics.flush.calls == disk.flush_calls);
            assert(metrics.device_write_bytes == 8 * MemoryDisk::block_size);
            assert(metrics.log_data_bytes_succeeded == 2 * MemoryDisk::block_size);
            assert(metrics.checkpoint_data_bytes_succeeded == metrics.log_data_bytes_succeeded);
            if (limit == 1) baseline = disk.durable;
            assert(disk.live == baseline && disk.durable == baseline);
            if (limit != 3) continue;

            // Lose the descriptor but persist the following image in a
            // shorter transaction. The prior durable checkpoint must survive.
            disk.fail_at = int(disk.operation + 4); // Anchor, flush, invalidate commit slot, flush.
            disk.persist_failed = true;
            disk.failed_mask = 2;
            xjext4::BlockUpdate next{7, newer.data()};
            assert(journal.commit(&next, 1) == -EIO && journal.failed());
            assert(metrics.log_data_bytes_succeeded == 2 * MemoryDisk::block_size);
            assert(!std::memcmp(disk.block(MemoryDisk::first + 2), newer.data(), newer.size()));
            xjext4::Journal recovery{};
            bool replayed = true;
            assert(recovery.open(disk.device()) == 0 && recovery.recover(replayed) == 0 && !replayed);
            assert(!std::memcmp(disk.block(7), first.data(), first.size()));
            assert(!std::memcmp(disk.block(9), second.data(), second.size()));
        }

        // A physically separate descriptor must be sent on its own even
        // when all three logical blocks would fit in the gather buffer.
        MemoryDisk split;
        split.initialize(true, 0xffffffffU, version);
        split.batch = true;
        auto parameters = split.device();
        parameters.workspace = workspace.get();
        parameters.maximum_transfer_blocks = 3;
        parameters.defer_checkpoint_clear = true;
        parameters.map = [](void *context, uint32_t logical, uint64_t &physical) {
            if (!MemoryDisk::map(context, logical, physical)) return false;
            if (logical == 1) physical += MemoryDisk::length;
            return true;
        };
        xjext4::Journal journal{};
        assert(journal.open(parameters) == 0 && journal.commit(updates, 2) == 0);
        assert(split.write_calls == 7 && split.largest_write == 2 * MemoryDisk::block_size);
        assert(be32(split.block(MemoryDisk::first + 1 + MemoryDisk::length)) == kMagic);
        assert(be32(split.block(MemoryDisk::first + 1)) == 0);
    }
}

static void batch_test()
{
    cache_test();
    descriptor_batch_test();
    Bytes payload[16];
    for (unsigned i = 0; i < 16; ++i)
    {
        payload[i] = value(0x70 + i);
        if (!(i % 3)) put32(payload[i].data(), kMagic);
    }
    auto workspace = std::make_unique<xjext4::JournalWorkspace>();
    unsigned checked = 0;
    auto recover = [&](const Bytes &snapshot, const Bytes &original, bool fragment)
    {
        MemoryDisk recovered;
        recovered.fragment = fragment;
        recovered.live = recovered.durable = snapshot;
        xjext4::Journal journal{};
        assert(journal.open(recovered.device()) == 0);
        bool replayed;
        assert(journal.recover(replayed) == 0);
        bool old = true, changed = true;
        for (unsigned i = 0; i < 16; ++i)
        {
            old &= !std::memcmp(recovered.block(7 + i), original.data() + (7 + i) * 1024, 1024);
            changed &= !std::memcmp(recovered.block(7 + i), payload[i].data(), 1024);
        }
        assert(old || changed);
        ++checked;
    };
    for (unsigned version : {0U, 2U, 3U})
    {
        for (bool fragment : {false, true})
        {
            // Scramble the input order in the fragmented-log case. The
            // descriptor and log retain it, but a checkpoint can gather
            // all sixteen adjacent targets in a single physical write.
            xjext4::BlockUpdate updates[16];
            for (unsigned i = 0; i < 16; ++i)
            {
                unsigned index = fragment ? (i * 7) % 16 : i;
                updates[i] = {7 + index, payload[index].data()};
            }
            MemoryDisk baseline;
            baseline.initialize(true, 0xffffffffU, version);
            baseline.fragment = fragment;
            Bytes initial = baseline.live;
            xjext4::Journal original{};
            auto fallback = baseline.device();
            fallback.maximum_transfer_blocks = 16; // No workspace still means single-block I/O.
            assert(original.open(fallback) == 0 && original.commit(updates, 16) == 0);
            assert(baseline.largest_write == 1024);
            for (unsigned maximum : {2U, 3U, 16U, 0xffffffffU})
            {
                if (version && (maximum == 2 || maximum == 0xffffffffU)) continue;
                MemoryDisk batched;
                batched.live = batched.durable = initial;
                batched.fragment = fragment;
                batched.batch = true;
                auto parameters = batched.device();
                parameters.workspace = workspace.get();
                parameters.maximum_transfer_blocks = maximum;
                xjext4::Journal journal{};
                assert(journal.open(parameters) == 0 && journal.commit(updates, 16) == 0);
                assert(batched.live == baseline.live && batched.flush_calls == baseline.flush_calls);
                assert(batched.write_calls < baseline.write_calls && batched.largest_write > 1024);
                assert(batched.largest_write <= (maximum < 16 ? maximum : 16) * 1024);
                if (maximum >= 16) assert(batched.largest_write == 16 * MemoryDisk::block_size);
                for (unsigned i = 0; i < 16; ++i)
                    assert(updates[i].block == 7 + (fragment ? (i * 7) % 16 : i));
                Bytes pending;
                for (const auto &snapshot : batched.snapshots)
                {
                    recover(snapshot.all_writes, initial, fragment);
                    recover(snapshot.flushed, initial, fragment);
                    const uint8_t *super = snapshot.all_writes.data() + MemoryDisk::first * 1024;
                    const uint8_t *commit = super + 18 * 1024;
                    if (pending.empty() && be32(super + 28) == 1 && be32(commit) == kMagic &&
                        be32(commit + 4) == 2 && !std::memcmp(snapshot.all_writes.data() + 7 * 1024,
                                                            initial.data() + 7 * 1024, 16 * 1024))
                        pending = snapshot.all_writes;
                }
                if (!fragment && version == 0 && maximum == 16)
                    std::cout << "16-image journal commit writes: " << baseline.write_calls << " -> "
                              << batched.write_calls << "; flushes: " << batched.flush_calls << "\n";
                for (unsigned cut = 0; cut < batched.operation; ++cut)
                {
                    for (uint32_t mask : {0U, 0xffffffffU, 0x55555555U, 0x8001U})
                    {
                        MemoryDisk failed;
                        failed.live = failed.durable = initial;
                        failed.fragment = fragment;
                        failed.batch = true;
                        failed.fail_at = int(cut);
                        failed.persist_failed = mask != 0;
                        failed.failed_mask = mask;
                        parameters.context = &failed;
                        xjext4::Journal instance{};
                        assert(instance.open(parameters) == 0 && instance.commit(updates, 16) == -EIO);
                        unsigned stopped = failed.operation;
                        assert(instance.failed() && instance.commit(updates, 16) == -EIO &&
                               failed.operation == stopped);
                        recover(failed.live, initial, fragment);
                        recover(failed.durable, initial, fragment);
                    }
                }
                assert(!pending.empty());
                MemoryDisk replay;
                replay.live = replay.durable = pending;
                replay.fragment = fragment;
                replay.batch = true;
                parameters.context = &replay;
                xjext4::Journal recovery{};
                bool replayed;
                assert(recovery.open(parameters) == 0 && recovery.recover(replayed) == 0 && replayed);
                assert(replay.live == baseline.live && replay.largest_write <= (maximum < 16 ? maximum : 16) * 1024);
                for (unsigned cut = 0; cut < replay.operation; ++cut)
                    for (uint32_t mask : {0U, 0xffffffffU, 0x55555555U, 0x8001U})
                    {
                        MemoryDisk failed;
                        failed.live = failed.durable = pending;
                        failed.fragment = fragment;
                        failed.batch = true;
                        failed.fail_at = int(cut);
                        failed.persist_failed = mask != 0;
                        failed.failed_mask = mask;
                        parameters.context = &failed;
                        xjext4::Journal instance{};
                        assert(instance.open(parameters) == 0 && instance.recover(replayed) == -EIO &&
                               instance.failed());
                        recover(failed.live, initial, fragment);
                        recover(failed.durable, initial, fragment);
                    }
            }
        }
    }
    std::cout << "batched journal: " << checked << " crash/subset states, fragmentation, checksums and wrap passed\n";
}

static void self_test()
{
    MemoryDisk clean;
    clean.initialize();
    const Bytes initial = clean.live;
    Bytes old_a = value(0x11), old_b = value(0x22), new_a = value(0x77), new_b = value(0x88);
    put32(new_a.data(), kMagic); // Must be escaped in the journal, restored at home.
    xjext4::BlockUpdate updates[] = {{7, new_a.data()}, {9, new_b.data()}};
    xjext4::Journal journal;
    assert(journal.open(clean.device()) == 0 && journal.usable() && !journal.has_pending());
    assert(journal.commit(updates, 2) == 0 && journal.sequence() == 2);
    assert(be32(clean.block(MemoryDisk::first) + 24) == 2);
    assert(std::memcmp(clean.block(7), new_a.data(), new_a.size()) == 0);
    assert(std::memcmp(clean.block(9), new_b.data(), new_b.size()) == 0);
    Bytes pending;
    for (const auto &snapshot : clean.snapshots)
    {
        assert_atomic_recovery(snapshot.all_writes, old_a, old_b, new_a, new_b);
        assert_atomic_recovery(snapshot.flushed, old_a, old_b, new_a, new_b);
        const uint8_t *super = snapshot.all_writes.data() + MemoryDisk::first * MemoryDisk::block_size;
        const uint8_t *commit = super + 4 * MemoryDisk::block_size;
        const uint8_t *home = snapshot.all_writes.data() + 7 * MemoryDisk::block_size;
        if (pending.empty() && be32(super + 28) == 1 && be32(commit) == kMagic && be32(commit + 4) == 2 &&
            std::memcmp(home, old_a.data(), old_a.size()) == 0)
            pending = snapshot.all_writes;
    }
    assert(!pending.empty());
    {
        MemoryDisk accepted;
        accepted.initialize();
        auto parameters = accepted.device();
        parameters.validate_transaction = MemoryDisk::validate_transaction;
        xjext4::Journal instance;
        assert(instance.open(parameters) == 0 && instance.commit(updates, 2) == 0);
        assert(accepted.transaction_validations == 1 && accepted.validated_magic && !instance.has_pending());
    }
    {
        MemoryDisk rejected;
        rejected.initialize();
        auto parameters = rejected.device();
        parameters.validate_transaction = MemoryDisk::validate_transaction;
        auto before = rejected.live;
        Bytes incompatible = value(0x66);
        xjext4::BlockUpdate inconsistent[] = {{7, new_a.data()}, {9, incompatible.data()}};
        xjext4::Journal instance;
        assert(instance.open(parameters) == 0 && instance.commit(inconsistent, 2) == -EOPNOTSUPP);
        assert(rejected.transaction_validations == 1 && rejected.validated_magic && !rejected.operation &&
               before == rejected.live && instance.usable() && !instance.has_pending());
    }
    {
        MemoryDisk accepted;
        accepted.live = accepted.durable = pending;
        // Checkpointing might have torn either home copy. Policy validation
        // must inspect complete committed after-images rather than those homes.
        std::memset(accepted.block(7) + 200, 0xee, 300);
        std::memset(accepted.block(9), 0x01, 200);
        auto parameters = accepted.device();
        parameters.validate_transaction = MemoryDisk::validate_transaction;
        xjext4::Journal instance;
        bool replayed;
        assert(instance.open(parameters) == 0 && instance.recover(replayed) == 0 && replayed);
        assert(accepted.transaction_validations == 1 && accepted.validated_magic && !instance.has_pending());
        assert(!std::memcmp(accepted.block(7), new_a.data(), new_a.size()));
        assert(!std::memcmp(accepted.block(9), new_b.data(), new_b.size()));
    }
    {
        MemoryDisk rejected;
        rejected.live = rejected.durable = pending;
        rejected.block(MemoryDisk::first + 3)[0] = 0x66;
        auto parameters = rejected.device();
        parameters.validate_transaction = MemoryDisk::validate_transaction;
        auto before = rejected.live;
        xjext4::Journal instance;
        bool replayed;
        assert(instance.open(parameters) == 0 && instance.recover(replayed) == -EOPNOTSUPP && !replayed);
        assert(rejected.transaction_validations == 1 && !rejected.operation && before == rejected.live &&
               instance.usable() && instance.has_pending());
    }
    {
        MemoryDisk rejected;
        rejected.live = rejected.durable = pending;
        rejected.read_error_during_transaction = true;
        auto parameters = rejected.device();
        parameters.validate_transaction = MemoryDisk::validate_transaction;
        auto before = rejected.live;
        xjext4::Journal instance;
        bool replayed;
        assert(instance.open(parameters) == 0 && instance.recover(replayed) == -EIO && !replayed);
        assert(rejected.transaction_validations == 1 && !rejected.operation && before == rejected.live &&
               instance.failed() && instance.has_pending());
    }
    {
        MemoryDisk rejected;
        rejected.initialize();
        rejected.rejected_target = 9;
        auto parameters = rejected.device();
        parameters.validate = MemoryDisk::validate;
        auto before = rejected.live;
        xjext4::Journal instance;
        assert(instance.open(parameters) == 0);
        assert(instance.commit(updates, 2) == -EOPNOTSUPP);
        assert(rejected.validations == 2 && rejected.validated_magic && !rejected.operation &&
               before == rejected.live && instance.usable() && !instance.has_pending());
    }
    {
        MemoryDisk rejected;
        rejected.live = rejected.durable = pending;
        rejected.rejected_target = 9;
        auto parameters = rejected.device();
        parameters.validate = MemoryDisk::validate;
        auto before = rejected.live;
        xjext4::Journal instance;
        assert(instance.open(parameters) == 0);
        bool replayed;
        assert(instance.recover(replayed) == -EOPNOTSUPP && !replayed);
        assert(rejected.validations == 2 && rejected.validated_magic && !rejected.operation &&
               before == rejected.live && instance.usable() && instance.has_pending());
    }
    // Failed commands may have completed in hardware. Both possibilities must
    // latch the old instance, and a fresh mount must recover an atomic result.
    unsigned boundaries = clean.operation;
    for (unsigned index = 0; index < boundaries; ++index)
    {
        for (bool persisted : {false, true})
        {
            MemoryDisk failed;
            failed.live = failed.durable = initial;
            failed.fail_at = int(index);
            failed.persist_failed = persisted;
            xjext4::Journal instance;
            assert(instance.open(failed.device()) == 0);
            assert(instance.commit(updates, 2) == -EIO && instance.failed() && !instance.usable());
            unsigned operations = failed.operation;
            bool replayed;
            assert(instance.commit(updates, 2) == -EIO && instance.recover(replayed) == -EIO);
            assert(failed.operation == operations);
            assert_atomic_recovery(failed.live, old_a, old_b, new_a, new_b);
            assert_atomic_recovery(failed.durable, old_a, old_b, new_a, new_b);
        }
    }
    {
        MemoryDisk recovered;
        recovered.live = recovered.durable = pending;
        xjext4::Journal instance;
        assert(instance.open(recovered.device()) == 0);
        bool replayed;
        assert(instance.recover(replayed) == 0 && replayed);
        for (unsigned index = 0; index < recovered.operation; ++index)
        {
            for (bool persisted : {false, true})
            {
                MemoryDisk failed;
                failed.live = failed.durable = pending;
                failed.fail_at = int(index);
                failed.persist_failed = persisted;
                xjext4::Journal recovery;
                assert(recovery.open(failed.device()) == 0);
                assert(recovery.recover(replayed) == -EIO && recovery.failed());
                assert_atomic_recovery(failed.live, old_a, old_b, new_a, new_b);
                assert_atomic_recovery(failed.durable, old_a, old_b, new_a, new_b);
            }
        }
    }
    {
        MemoryDisk ring;
        ring.live = ring.durable = pending;
        Bytes records[4];
        for (unsigned index = 0; index < 4; ++index)
            records[index] = Bytes(ring.block(MemoryDisk::first + 1 + index),
                                   ring.block(MemoryDisk::first + 1 + index) + MemoryDisk::block_size);
        unsigned positions[] = {62, 63, 1, 2};
        for (unsigned index = 0; index < 4; ++index)
            std::memcpy(ring.block(MemoryDisk::first + positions[index]), records[index].data(), MemoryDisk::block_size);
        put32(ring.block(MemoryDisk::first) + 28, 62);
        assert_atomic_recovery(ring.live, old_a, old_b, new_a, new_b);
    }
    for (unsigned corruption = 0; corruption < 5; ++corruption)
    {
        MemoryDisk unknown;
        unknown.live = unknown.durable = pending;
        uint8_t *descriptor = unknown.block(MemoryDisk::first + 1);
        if (corruption == 0) put32(descriptor + 16, 0x10); // Unknown tag flag.
        if (corruption == 1) descriptor[20] ^= 1; // Wrong explicit UUID.
        if (corruption == 2) put32(unknown.block(MemoryDisk::first + 2), 0x1234); // Bad escape representation.
        if (corruption == 3) put32(descriptor + 12, MemoryDisk::first + 17); // Journal overlap.
        if (corruption == 4)
        {
            auto *next = unknown.block(MemoryDisk::first + 5);
            put32(next, kMagic); put32(next + 4, 1); put32(next + 8, 2);
        }
        Bytes before = unknown.live;
        xjext4::Journal rejected;
        assert(rejected.open(unknown.device()) == 0);
        bool replayed;
        assert(rejected.recover(replayed) < 0 && !replayed && !unknown.operation && before == unknown.live);
    }
    {
        MemoryDisk disk;
        disk.initialize();
        auto parameters = disk.device();
        parameters.mapped_blocks = 4097;
        parameters.journal_bytes = uint64_t(parameters.mapped_blocks) * parameters.block_size;
        xjext4::Journal rejected;
        assert(rejected.open(parameters) == -EOPNOTSUPP && !disk.operation);
    }
    {
        MemoryDisk disk;
        disk.initialize();
        std::vector<Bytes> data(16, Bytes(MemoryDisk::block_size));
        xjext4::BlockUpdate maximum[16];
        for (unsigned index = 0; index < 16; ++index)
        {
            std::memset(data[index].data(), int(0x70 + index), MemoryDisk::block_size);
            maximum[index] = {20 + index, data[index].data()};
        }
        xjext4::Journal instance;
        assert(instance.open(disk.device()) == 0 && instance.commit(maximum, 16) == 0);
        for (unsigned index = 0; index < 16; ++index)
            assert(std::memcmp(disk.block(20 + index), data[index].data(), MemoryDisk::block_size) == 0);
    }
    for (unsigned offset : {0x24U, 0x28U, 0x2cU})
    {
        MemoryDisk invalid;
        invalid.initialize();
        put32(invalid.block(MemoryDisk::first) + offset, 0x40);
        auto before = invalid.live;
        xjext4::Journal rejected;
        assert(rejected.open(invalid.device()) < 0 && invalid.live == before && !invalid.operation);
    }
    {
        MemoryDisk invalid;
        invalid.initialize();
        invalid.alias = true;
        xjext4::Journal rejected;
        assert(rejected.open(invalid.device()) == -EUCLEAN && !invalid.operation);
    }
    {
        MemoryDisk disk;
        disk.initialize();
        disk.fragment = true;
        xjext4::Journal accepted;
        assert(accepted.open(disk.device()) == 0);
        xjext4::BlockUpdate overlap = {MemoryDisk::first + 7 + MemoryDisk::length, new_a.data()};
        assert(accepted.commit(&overlap, 1) == -EINVAL && !disk.operation);
        assert(accepted.commit(updates, 2) == 0);
    }
    {
        MemoryDisk invalid;
        invalid.initialize();
        auto parameters = invalid.device();
        parameters.journal_bytes -= MemoryDisk::block_size;
        xjext4::Journal rejected;
        assert(rejected.open(parameters) == -EINVAL);
        parameters = invalid.device();
        parameters.uuid[0] ^= 1;
        assert(rejected.open(parameters) == -EUCLEAN);
    }
    {
        MemoryDisk disk;
        disk.initialize();
        xjext4::Journal instance;
        assert(instance.open(disk.device()) == 0);
        xjext4::BlockUpdate overlap = {MemoryDisk::first + 4, new_a.data()};
        assert(instance.commit(&overlap, 1) == -EINVAL && !disk.operation);
        xjext4::BlockUpdate duplicate[] = {{7, new_a.data()}, {7, new_b.data()}};
        assert(instance.commit(duplicate, 2) == -EINVAL && !disk.operation);
        assert(instance.commit(updates, 17) == -EINVAL && !disk.operation);
    }
    {
        MemoryDisk disk;
        disk.high = true;
        disk.initialize(true, 0xffffffffU);
        xjext4::Journal instance;
        assert(instance.open(disk.device()) == 0);
        xjext4::BlockUpdate wide[] = {{(1ULL << 32) + 7, new_a.data()}, {(1ULL << 32) + 9, new_b.data()}};
        assert(instance.commit(wide, 2) == 0 && instance.sequence() == 0);
    }
    {
        MemoryDisk disk;
        disk.initialize();
        put32(disk.block(MemoryDisk::first) + 28, 1);
        auto *record = disk.block(MemoryDisk::first + 1);
        put32(record, kMagic);
        put32(record + 4, 5); // Malformed revoke lacks the minimum r_count header.
        put32(record + 8, 1);
        auto before = disk.live;
        xjext4::Journal instance;
        assert(instance.open(disk.device()) == 0 && instance.has_pending());
        bool replayed;
        assert(instance.recover(replayed) == -EUCLEAN && disk.live == before && !disk.operation);
        assert(instance.commit(updates, 2) == -EBUSY);
    }
    {
        MemoryDisk disk;
        disk.initialize();
        xjext4::Journal instance;
        assert(instance.open(disk.device()) == 0);
        disk.read_error = true;
        // Empty journals need no reads during recover; force a pending anchor.
        auto parameters = disk.device();
        assert(instance.open(parameters) == -EIO && instance.failed());
    }
    std::cout << "journal atomic crash prefixes, failed I/O, features and bounds passed ("
              << boundaries << " mutation boundaries)\n";
    checksum_fault_tests();
}

// Keep a compact trace of requests. Reconstruct reordered persistence
// independently of the writer, then mount each snapshot with the ordinary reader.
struct AlternatingDisk
{
    static constexpr unsigned size = 4096, base = 128, blocks = 384;
    struct Request
    {
        uint64_t block;
        Bytes data; // Empty for a flush.
    };
    Bytes live = Bytes(blocks * size);
    std::vector<Request> trace;
    bool fragmented = false;
    unsigned length = 232;
    unsigned compatibility_reads = 0;
    bool fail_compatibility_read = false;
    int fail_at = -1;

    unsigned physical(unsigned logical) const
    {
        if (fragmented && (logical == 4 || logical == 5 || logical == 120 || logical == 121)) logical ^= 1;
        return base + logical;
    }

    uint8_t *log(unsigned logical) { return live.data() + physical(logical) * size; }

    xjext4::JournalDevice device(xjext4::JournalWorkspace *workspace)
    {
        xjext4::JournalDevice io{};
        io.context = this;
        io.block_size = size;
        io.filesystem_blocks = blocks;
        io.mapped_blocks = length;
        io.journal_bytes = length * size;
        io.maximum_transfer_blocks = 32;
        io.workspace = workspace;
        io.defer_checkpoint_clear = true;
        io.map = [](void *ctx, uint32_t logical, uint64_t &block)
        {
            auto &disk = *static_cast<AlternatingDisk *>(ctx);
            block = disk.physical(logical);
            return logical < disk.length;
        };
        io.read = [](void *ctx, uint64_t block, void *buffer, uint32_t bytes)
        {
            assert(block < blocks && bytes == size);
            auto &disk = *static_cast<AlternatingDisk *>(ctx);
            if (block == disk.physical(1))
            {
                ++disk.compatibility_reads;
                if (disk.fail_compatibility_read) return false;
            }
            std::memcpy(buffer, disk.live.data() + block * size, bytes);
            return true;
        };
        io.write = [](void *ctx, uint64_t block, const void *buffer, uint32_t bytes)
        {
            auto &disk = *static_cast<AlternatingDisk *>(ctx);
            assert(bytes && bytes % size == 0 && bytes <= 32 * size && block + bytes / size <= blocks);
            const auto *src = static_cast<const uint8_t *>(buffer);
            disk.trace.push_back({block, Bytes(src, src + bytes)});
            std::memcpy(disk.live.data() + block * size, buffer, bytes);
            return int(disk.trace.size()) != disk.fail_at;
        };
        io.flush = [](void *ctx)
        {
            auto &disk = *static_cast<AlternatingDisk *>(ctx);
            disk.trace.push_back({0, {}});
            return int(disk.trace.size()) != disk.fail_at;
        };
        return io;
    }

    void initialize(unsigned version, unsigned first = 1)
    {
        // Old log bytes must never be interpreted as a new commit or stop.
        std::memset(log(1), 0xb9, (length - 1) * size);
        std::memset(log(1) + 512, 0, size - 512);
        auto *super = log(0);
        std::memset(super, 0, size);
        put32(super, kMagic);
        put32(super + 4, 4);
        put32(super + 12, size);
        put32(super + 16, length);
        put32(super + 20, first);
        put32(super + 24, 0xfffffffeU);
        put32(super + 40, 3 | (version == 2 ? 8 : version == 3 ? 16 : 0));
        put32(super + 64, 1);
        if (version)
        {
            super[0x50] = 4;
            put32(super + 0xfc, crc32c(super, 1024));
        }
    }
};

static void alternating_compatibility_test(unsigned version, xjext4::JournalWorkspace *workspace)
{
    using Disk = AlternatingDisk;
    constexpr unsigned size = Disk::size;
    Disk disk;
    disk.initialize(version);
    Bytes blank(size), data(size, 0x73);
    xjext4::BlockUpdate single = {1, blank.data()};
    // Produce an actual previous-TID descriptor spanning multiple sectors
    // with the in-place writer. Its checkpoint is already durable.
    xjext4::Journal writer{};
    assert(writer.open(disk.device(workspace)) == 0 && writer.enable_extended_updates() == 64);
    xjext4::BlockUpdate updates[64];
    for (unsigned i = 0; i < 64; ++i) updates[i] = {i + 1, data.data()};
    assert(writer.commit(updates, 64) == 0 && writer.sync() == 0);
    assert(!be32(disk.log(0) + 28) && be32(disk.log(1) + 8) == be32(disk.log(0) + 24) - 1);
    assert(std::memcmp(disk.log(1) + 512, blank.data(), size - 512));
    const Bytes before = disk.live;
    // Fail the initial read, tail write, tail flush or header clear. No
    // failure may publish the new anchor or allow the same session to retry.
    for (int cut = 0; cut <= 3; ++cut)
    {
        Disk failed;
        failed.live = before;
        failed.fail_compatibility_read = !cut;
        failed.fail_at = cut;
        xjext4::Journal broken{};
        assert(broken.open(failed.device(workspace)) == 0 && broken.enable_extended_updates(true) == 112);
        assert(broken.enable_alternating_log() && broken.commit(&single, 1) == -EIO && broken.failed());
        assert(broken.sync() == -EIO && broken.commit(&single, 1) == -EIO);
        assert(failed.compatibility_reads == 1 && failed.trace.size() == unsigned(cut));
        assert(!be32(failed.log(0) + 28) && !std::memcmp(failed.live.data(), before.data(), Disk::base * size));
    }
    disk.trace.clear();
    assert(writer.open(disk.device(workspace)) == 0 && writer.enable_extended_updates(true) == 112);
    assert(writer.enable_alternating_log() && !disk.compatibility_reads);
    assert(writer.commit(&single, 1) == 0 && disk.compatibility_reads == 1);
    assert(disk.trace.size() >= 3 && disk.trace[1].data.empty());
    const auto &tail = disk.trace[0], &header = disk.trace[2];
    assert(tail.block == disk.physical(1) && tail.data.size() == size);
    assert(!std::memcmp(tail.data.data(), before.data() + disk.physical(1) * size, 512));
    assert(!std::memcmp(tail.data.data() + 512, blank.data(), size - 512));
    assert(header.block == disk.physical(1) && header.data == blank);
    // Power fails during either write. Enumerate all distinct subsets of
    // changed sectors, respecting the flush separating the two writes.
    Disk replay;
    Bytes stable = before;
    for (const auto *request : {&tail, &header})
    {
        auto *slot = stable.data() + request->block * size;
        unsigned changed = 0;
        for (unsigned i = 0; i < size / 512; ++i)
            if (std::memcmp(slot + i * 512, request->data.data() + i * 512, 512)) changed |= 1U << i;
        for (unsigned mask = changed;; mask = (mask - 1) & changed)
        {
            replay.live = stable;
            for (unsigned i = 0; i < size / 512; ++i)
                if (mask & (1U << i)) std::memcpy(replay.log(1) + i * 512, request->data.data() + i * 512, 512);
            // Boot the in-place writer again and lose power just after it
            // publishes start=1, before it can replace the descriptor.
            replay.trace.clear();
            replay.fail_at = 2;
            xjext4::Journal legacy{}, cold{};
            assert(legacy.open(replay.device(workspace)) == 0 && legacy.commit(&single, 1) == -EIO);
            assert(be32(replay.log(0) + 28) == 1);
            replay.fail_at = -1;
            bool replayed = false;
            assert(cold.open(replay.device(workspace)) == 0 && cold.recover(replayed) == 0);
            assert(!replayed && !cold.has_pending() && !be32(replay.log(0) + 28));
            assert(!std::memcmp(replay.live.data(), before.data(), Disk::base * size));
            if (!mask) break;
        }
        std::memcpy(slot, request->data.data(), size);
    }
    // Reopen with a blank slot. Probe once, then retain that knowledge
    // across sync without issuing any more compatibility writes.
    disk.live = stable;
    disk.compatibility_reads = 0;
    disk.trace.clear();
    assert(writer.open(disk.device(workspace)) == 0 && writer.enable_extended_updates(true) == 112);
    assert(writer.enable_alternating_log() && !disk.compatibility_reads);
    for (unsigned i = 0; i < 2; ++i)
    {
        assert(writer.commit(&single, 1) == 0 && writer.sync() == 0);
        assert(disk.compatibility_reads == 1);
        for (const auto &request : disk.trace) assert(request.block != disk.physical(1));
        disk.trace.clear();
    }
}

static void alternating_test()
{
    using Disk = AlternatingDisk;
    constexpr unsigned size = Disk::size;
    auto workspace = std::make_unique<xjext4::JournalWorkspace>();
    auto scratch = std::make_unique<xjext4::JournalWorkspace>();
    Bytes blank(size);
    xjext4::BlockUpdate single = {1, blank.data()};
    for (unsigned config = 0; config < 7; ++config)
    {
        Disk disk;
        if (config == 0) disk.length = 231; // Only 230 usable slots.
        if (config == 1) disk.length = 233;
        disk.initialize(0, config == 1 ? 2 : 1);
        auto io = disk.device(config == 2 ? nullptr : workspace.get());
        if (config == 3) io.maximum_transfer_blocks = 1;
        if (config == 4) io.defer_checkpoint_clear = false;
        xjext4::Journal journal{};
        assert(journal.open(io) == 0);
        journal.enable_extended_updates(config != 5);
        if (config == 6)
        {
            assert(journal.commit(&single, 1) == 0);
            assert(!journal.enable_alternating_log()); // Unsynced in-place anchor.
            xjext4::Journal pending{};
            assert(pending.open(disk.device(scratch.get())) == 0 && pending.has_pending());
            assert(pending.enable_extended_updates(true) == 112 && !pending.enable_alternating_log());
            assert(journal.sync() == 0 && journal.enable_alternating_log());
        }
        else assert(!journal.enable_alternating_log() && disk.trace.empty());
    }
    unsigned states = 0, failures = 0;
    for (unsigned version : {0U, 2U, 3U})
    {
        alternating_compatibility_test(version, workspace.get());
        Disk disk, replay;
        disk.fragmented = replay.fragmented = version == 2;
        disk.initialize(version);
        xjext4::Performance metrics{};
        auto parameters = disk.device(workspace.get());
        parameters.performance = &metrics;
        xjext4::Journal journal{};
        assert(journal.open(parameters) == 0);
        assert(journal.enable_extended_updates(true) == 112);
        assert(journal.enable_alternating_log() && disk.trace.empty());
        unsigned round = 0;
        for (unsigned count : {112U, 1U, 3U, 112U})
        {
            const unsigned start = round % 2 ? 117 : 2;
            const uint32_t tid = 0xfffffffeU + round;
            Bytes payload(count * size, uint8_t(0x40 + round));
            put32(payload.data(), kMagic);
            std::vector<xjext4::BlockUpdate> updates;
            for (unsigned i = 0; i < count; ++i)
            {
                payload[i * size + 4] = uint8_t(i);
                updates.push_back({i + 1, payload.data() + i * size});
            }
            disk.trace.clear();
            metrics = {};
            const Bytes before = disk.live;
            const auto previous = journal;
            assert(journal.commit(updates.data(), count) == 0 && journal.sequence() == tid + 1);
            assert(metrics.flush.calls == 3 && metrics.transactions_committed == 1);
            assert(metrics.log_data_bytes_succeeded == count * size);
            assert(metrics.checkpoint_data_bytes_succeeded == count * size);
            const Bytes after = disk.live;
            const auto requests = std::move(disk.trace);
            auto recover = [&](const Bytes &snapshot, bool committed)
            {
                replay.live = snapshot;
                replay.trace.clear();
                if (committed && count < 112)
                {
                    // A malformed next-TID record beyond the blank stop
                    // must never be visited by either recovery scan.
                    auto *stale = replay.log(start + count + 3);
                    put32(stale, kMagic);
                    put32(stale + 4, 0xdead);
                    put32(stale + 8, tid + 1);
                }
                xjext4::Journal cold{};
                bool replayed = false;
                assert(cold.open(replay.device(scratch.get())) == 0);
                assert(cold.recover(replayed) == 0 && !cold.has_pending());
                assert(std::memcmp(replay.live.data(), (committed ? after : before).data(), Disk::base * size) == 0);
                ++states;
            };
            Bytes stable = before, current = before;
            unsigned phase = 0, writes = 0;
            const unsigned slot = disk.physical(start + count + 1);
            for (const auto &request : requests)
            {
                if (request.data.empty())
                {
                    assert(writes && phase < 3);
                    if (!phase)
                    {
                        if (!disk.fragmented) assert(writes == (count + 3 + 31) / 32 + (round == 0));
                        auto log = [&](unsigned n) { return current.data() + disk.physical(n) * size; };
                        const unsigned other = start == 2 ? 117 : 2;
                        assert(!std::memcmp(log(other), before.data() + (Disk::base + other) * size, 115 * size));
                        assert(!std::memcmp(log(1), blank.data(), size));
                        assert(be32(log(start)) == kMagic && be32(log(start) + 8) == tid);
                        assert(!std::memcmp(log(start + count + 1), blank.data(), size));
                        assert(!std::memcmp(log(start + count + 2), blank.data(), size));
                    }
                    if (phase == 1) assert(writes == 2);
                    stable = current;
                    recover(stable, phase >= 1);
                    ++phase;
                    writes = 0;
                    continue;
                }
                if (!phase) assert(request.block > Disk::base);
                if (phase == 1)
                {
                    assert(request.data.size() == size && request.block == (writes ? slot : Disk::base));
                    if (!writes) assert(be32(request.data.data() + 28) == start);
                }
                if (phase == 2) assert(request.block < Disk::base);
                // Lose all earlier writes in this phase, including the new
                // anchor when only the commit command reached the medium.
                Bytes reordered = stable;
                auto *destination = reordered.data() + request.block * size;
                std::memcpy(destination, request.data.data(), request.data.size());
                recover(reordered, phase == 2);
                // A gathered command may persist only alternating sectors.
                for (size_t offset = 512; offset < request.data.size(); offset += 1024)
                    std::memcpy(destination + offset, stable.data() + request.block * size + offset, 512);
                recover(reordered, phase == 2);
                std::memcpy(current.data() + request.block * size, request.data.data(), request.data.size());
                ++writes;
                recover(current, phase == 2 || (phase == 1 && writes == 2));
            }
            assert(phase == 3 && !writes && stable == after);
            // Restore the same serialized session and inject an error at
            // each request. A failed write may have reached disk in full.
            for (unsigned cut = 1; cut <= requests.size(); ++cut)
            {
                auto failed = previous;
                disk.live = before;
                disk.trace.clear();
                disk.fail_at = int(cut);
                assert(failed.commit(updates.data(), count) == -EIO && failed.failed());
                assert(failed.sync() == -EIO && failed.commit(&single, 1) == -EIO && disk.trace.size() == cut);
                ++failures;
            }
            disk.fail_at = -1;
            disk.live = after;
            ++round;
        }
        disk.trace.clear();
        assert(journal.sync() == 0 && disk.trace.size() == 2);
        assert(!be32(disk.log(0) + 28) && !std::memcmp(disk.log(1), blank.data(), size));
        assert(journal.sync() == 0 && disk.trace.size() == 3);
        // An old writer next publishes start=1 and loses power before
        // writing a descriptor. Its reader must still accept the blank slot.
        const Bytes old_home(disk.live.begin(), disk.live.begin() + Disk::base * size);
        disk.trace.clear();
        disk.fail_at = 2;
        xjext4::Journal legacy{}, cold{};
        assert(legacy.open(disk.device(workspace.get())) == 0 && legacy.commit(&single, 1) == -EIO);
        assert(be32(disk.log(0) + 28) == 1 && !std::memcmp(disk.log(1), blank.data(), size));
        disk.fail_at = -1;
        bool replayed = false;
        assert(cold.open(disk.device(scratch.get())) == 0 && cold.recover(replayed) == 0 && !replayed);
        assert(!std::memcmp(disk.live.data(), old_home.data(), old_home.size()));
    }
    std::cout << "alternating journal: " << states << " crash/reorder snapshots and " << failures
              << " failed requests, checksums, wrap and sync passed\n";
}

struct FileDisk
{
    int descriptor;
    uint32_t block_size;
    uint64_t journal_first;
    uint32_t journal_blocks;
    bool stop_home;
    std::vector<uint64_t> mapping;
    bool stop_commit = false;
    bool reject_large_policy = false;
    unsigned large_policy_calls = 0;

    static bool read(void *opaque, uint64_t block, void *output, uint32_t length)
    {
        auto &disk = *static_cast<FileDisk *>(opaque);
        return length == disk.block_size && block <= 0x7fffffffffffffffULL / length &&
               pread(disk.descriptor, output, length, off_t(block * length)) == ssize_t(length);
    }

    static bool write(void *opaque, uint64_t block, const void *input, uint32_t length)
    {
        auto &disk = *static_cast<FileDisk *>(opaque);
        bool journal = false;
        for (uint64_t physical : disk.mapping) if (physical == block) journal = true;
        if (disk.stop_home && !journal) return false;
        const auto *bytes = static_cast<const uint8_t *>(input);
        if (disk.stop_commit && journal && length == disk.block_size && be32(bytes) == kMagic && be32(bytes + 4) == 2)
            return false;
        return length && !(length % disk.block_size) && length <= 16 * disk.block_size &&
               block <= 0x7fffffffffffffffULL / disk.block_size &&
               pwrite(disk.descriptor, input, length, off_t(block * disk.block_size)) == ssize_t(length);
    }

    static bool flush(void *opaque) { return fsync(static_cast<FileDisk *>(opaque)->descriptor) == 0; }
    static bool map(void *opaque, uint32_t logical, uint64_t &physical)
    {
        auto &disk = *static_cast<FileDisk *>(opaque);
        if (logical >= disk.mapping.size()) return false;
        physical = disk.mapping[logical];
        return true;
    }

    static bool validate_large(void *opaque, const xjext4::JournalTransaction &transaction)
    {
        auto &disk = *static_cast<FileDisk *>(opaque);
        ++disk.large_policy_calls;
        assert(transaction.count > xjext4::Journal::kMaximumUpdates && transaction.find);
        uint8_t image[4096];
        for (unsigned remaining = transaction.count; remaining; --remaining)
        {
            unsigned index = remaining - 1, found = transaction.count;
            assert(transaction.find(transaction.context, transaction.blocks[index], found) && found == index);
            assert(transaction.read(transaction.context, found, image));
            for (unsigned offset = 0; offset < transaction.block_size; ++offset) assert(image[offset] == 0xa7);
        }
        unsigned absent;
        assert(!transaction.find(transaction.context, ~uint64_t(0), absent));
        return !disk.reject_large_policy;
    }
};

int main(int argc, char **argv)
{
    if (argc == 2 && std::string(argv[1]) == "selftest") { self_test(); return 0; }
    if (argc == 2 && std::string(argv[1]) == "batchtest") { batch_test(); return 0; }
    if (argc == 2 && std::string(argv[1]) == "deferredtest") { deferred_clear_test(); return 0; }
    if (argc == 2 && std::string(argv[1]) == "alternatingtest") { alternating_test(); return 0; }
    assert(argc == 11 || argc == 12);
    const std::string mode = argv[1];
    const bool growth = mode == "pending-growth" || mode == "reused-growth";
    FileDisk disk = {open(argv[2], O_RDWR), uint32_t(std::stoul(argv[3])), std::stoull(argv[4]),
                     uint32_t(std::stoul(argv[5])), mode == "pending" || mode == "pending-extended" ||
                     mode == "pending-growth", {}};
    assert(disk.descriptor >= 0);
    std::ifstream mapping(argv[10]);
    uint64_t physical;
    while (mapping >> physical) disk.mapping.push_back(physical);
    assert(disk.mapping.size() == disk.journal_blocks);
    auto workspace = std::make_unique<xjext4::JournalWorkspace>();
    xjext4::JournalDevice parameters = {&disk, FileDisk::read, FileDisk::write, FileDisk::flush, FileDisk::map,
        std::stoull(argv[6]), uint64_t(disk.journal_blocks) * disk.block_size,
        disk.block_size, disk.journal_blocks, {}, nullptr, nullptr, workspace.get(), 16, 0, nullptr, false};
    const bool reuse = mode == "reused-tail" || mode == "reused-growth";
    const bool alternate = mode == "pending-alternating";
    parameters.defer_checkpoint_clear = mode == "commit-retained" || mode == "equal-tail" || reuse || alternate;
    xjext4::Performance performance{};
    if (mode == "reused-growth") parameters.performance = &performance;
    const bool extended = mode == "commit-extended" || mode == "pending-extended" || mode == "reused-tail";
    if (extended)
    {
        assert(argc == 12);
        parameters.maximum_updates = xjext4::Journal::kExtendedUpdates;
    }
    if (mode == "recover-large" || mode == "reject-large-policy")
    {
        parameters.validate_transaction = FileDisk::validate_large;
        disk.reject_large_policy = mode == "reject-large-policy";
    }
    std::string uuid = argv[7];
    assert(uuid.size() == 32);
    for (unsigned i = 0; i < 16; ++i) parameters.uuid[i] = uint8_t(std::stoul(uuid.substr(i * 2, 2), nullptr, 16));
    xjext4::Journal journal;
    int opened = journal.open(parameters);
    if (std::string(argv[1]) == "reject-open")
    {
        assert(opened < 0);
        close(disk.descriptor);
        return 0;
    }
    assert(opened == 0);
    if (mode == "write-capacity" || mode == "growth-capacity")
    {
        std::cout << journal.enable_extended_updates(mode == "growth-capacity") << '\n';
        close(disk.descriptor);
        return 0;
    }
    if (mode == "reject" || mode == "reject-large-policy")
    {
        bool replayed;
        int result = journal.recover(replayed);
        if (mode == "reject-large-policy" && result != -EOPNOTSUPP) std::cerr << "recovery status " << result << '\n';
        assert(result < 0 && !replayed && journal.has_pending());
    }
    else if (mode == "recover" || mode == "discard" || mode == "recover-large")
    {
        bool replayed;
        int result = journal.recover(replayed);
        if (result) std::cerr << "recovery status " << result << '\n';
        assert(result == 0 &&
               replayed == (mode != "discard") && !journal.has_pending());
    }
    else
    {
        if (extended || growth)
        {
            assert(argc == 12);
            if (growth) assert(journal.enable_extended_updates(true) == xjext4::Journal::kGrowthUpdates);
            std::ifstream targets(argv[11]);
            std::vector<Bytes> images;
            std::vector<uint64_t> blocks;
            uint64_t block;
            while (targets >> block) blocks.push_back(block);
            assert(blocks.size() > 16 && blocks.size() <= (growth ? xjext4::Journal::kGrowthUpdates : 64));
            std::vector<xjext4::BlockUpdate> updates;
            for (unsigned i = 0; i < blocks.size(); ++i)
            {
                images.emplace_back(disk.block_size, uint8_t(0x40 + i));
                if (!i) put32(images.back().data(), kMagic);
            }
            for (unsigned i = 0; i < blocks.size(); ++i) updates.push_back({blocks[i], images[i].data()});
            int result = journal.commit(updates.data(), unsigned(updates.size()));
            assert(disk.stop_home ? result == -EIO && journal.failed() : result == 0);
            if (reuse)
            {
                // Keep the old header in the upper word across a commit
                // in the lower word. Also retain the original bit-63 case.
                // The final descriptor and images reach disk, its commit does not.
                assert(updates.size() == (growth ? xjext4::Journal::kGrowthUpdates : 64));
                assert(journal.commit(updates.data(), growth ? 64 : 1) == 0);
                if (growth)
                {
                    // Image 65 destroys the old 64-image header. The next
                    // 64-image commit must clear its slot, but leaves both
                    // higher headers (65 and 112) available for reuse.
                    performance = {};
                    assert(journal.commit(updates.data(), 65) == 0 && performance.flush.calls == 5);
                    assert(journal.commit(updates.data(), 64) == 0 && performance.flush.calls == 10);
                    assert(journal.commit(updates.data(), 65) == 0 && performance.flush.calls == 14);
                }
                for (auto &image : images) std::memset(image.data(), 0xa5, image.size());
                disk.stop_commit = true;
                assert(journal.commit(updates.data(), unsigned(updates.size())) == -EIO && journal.failed());
            }
            close(disk.descriptor);
            return 0;
        }
        Bytes first(disk.block_size, 0x77), second(disk.block_size, 0x88);
        put32(first.data(), kMagic);
        xjext4::BlockUpdate updates[] = {{std::stoull(argv[8]), first.data()}, {std::stoull(argv[9]), second.data()}};
        if (alternate)
        {
            assert(journal.enable_extended_updates(true) == 112 && journal.enable_alternating_log());
            std::memset(first.data() + 4, 0x55, first.size() - 4);
            std::memset(second.data(), 0x66, second.size());
            assert(journal.commit(updates, 2) == 0);
            std::memset(first.data() + 4, 0x77, first.size() - 4);
            std::memset(second.data(), 0x88, second.size());
            disk.stop_home = true;
        }
        int result = journal.commit(updates, 2);
        assert(disk.stop_home ? result == -EIO && journal.failed() : result == 0);
        if (mode == "equal-tail")
        {
            // Stop after the second descriptor and images have been flushed.
            // No sector of the new commit block reaches the disk.
            std::memset(first.data() + 4, 0x55, first.size() - 4);
            std::memset(second.data(), 0x99, second.size());
            disk.stop_commit = true;
            assert(journal.commit(updates, 2) == -EIO && journal.failed());
        }
    }
    if (mode == "recover-large" || mode == "reject-large-policy") assert(disk.large_policy_calls == 1);
    close(disk.descriptor);
    return 0;
}
