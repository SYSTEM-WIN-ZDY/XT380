// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <cassert>
#include <cstring>
#include <memory>
#include <vector>

using namespace xjext4;

struct Fixture
{
    WriteSession session{};
    WriteWorkspace workspace{};
    unsigned writes = 0;
    bool fail = false;

    const uint8_t *cached(uint64_t block) const
    {
        const auto &cache = workspace.read_cache;
        for (unsigned i = 0; i < ReadCache::kEntries; ++i)
            if (cache.rank[i] && cache.blocks[i] == block) return cache.data[i];
        return nullptr;
    }

    static bool write(void *context, uint64_t offset, const void *, Size bytes)
    {
        auto &fixture = *static_cast<Fixture *>(context);
        ++fixture.writes;
        const uint32_t size = fixture.session.volume_.block_size_;
        // A short device write may change any part of the range, even on failure.
        for (Size pos = 0; pos < bytes; pos += size) assert(!fixture.cached((offset + pos) / size));
        return !fixture.fail;
    }
};

static void check(uint32_t size, bool fail_log)
{
    auto fixture = std::make_unique<Fixture>();
    auto &session = fixture->session;
    auto &cache = fixture->workspace.read_cache;
    session.workspace_ = &fixture->workspace;
    session.volume_.blocks_ = 512;
    session.volume_.block_size_ = size;
    session.device_.context = fixture.get();
    session.device_.write = Fixture::write;
    session.journal_first_ = 200;
    session.journal_last_ = 263;
    session.journal_blocks_ = 64;
    for (unsigned i = 0; i < 64; ++i) session.journal_data_[i] = 263 - i;
    const unsigned count = JournalWorkspace::kMaximumTransferBlocks;
    std::vector<uint8_t> data(count * size, 0x5a);
    auto store = [&](unsigned block, unsigned blocks) {
        return WriteSession::journal_write(&session, block, data.data(), blocks * size);
    };

    // A full cache must retain every home block while the journal streams by.
    for (unsigned i = 0; i < ReadCache::kEntries; ++i)
        cache.complete_write(i * size, data.data(), size, size);
    assert(store(200, count) && store(264 - count, count));
    for (unsigned i = 0; i < ReadCache::kEntries; ++i) assert(fixture->cached(i));
    for (unsigned i = 200; i <= 263; ++i) assert(!fixture->cached(i));

    // A prior log read must go cold. Both adjacent home writes publish exact copies.
    cache.complete_write(200 * size, data.data(), size, size);
    assert(store(200, 1) && !fixture->cached(200));
    assert(store(198, 2) && store(264, 2));
    for (unsigned i : {198U, 199U, 264U, 265U})
        assert(fixture->cached(i) && !std::memcmp(fixture->cached(i), data.data(), size));

    // A fragmented mapping leaves a legitimate home block inside the physical span.
    session.journal_data_[0] = 265;
    session.journal_last_ = 265;
    assert(store(263, 2) && fixture->cached(263) && fixture->cached(264));
    assert(store(200, 1) && fixture->cached(200));

    // Quarantine both a failed home write and a failed contiguous log write.
    if (fail_log)
    {
        session.journal_data_[0] = 263;
        session.journal_last_ = 263;
        cache.complete_write(262 * size, data.data(), size, size);
    }
    fixture->fail = true;
    const unsigned target = fail_log ? 262 : 263;
    assert(!store(target, 2) && session.failed_ && !fixture->cached(target) && !fixture->cached(target + 1));
    const unsigned stopped = fixture->writes;
    assert(!store(200, 1) && fixture->writes == stopped);
}

int main()
{
    for (uint32_t size : {1024U, 2048U, 4096U})
        for (bool fail_log : {false, true}) check(size, fail_log);
}
