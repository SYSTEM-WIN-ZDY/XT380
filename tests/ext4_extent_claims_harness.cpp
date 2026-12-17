// SPDX-License-Identifier: Apache-2.0
// Compare contiguous extent claims with the unchanged per-block validator.
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <cassert>
#include <cerrno>
#include <cstring>
#include <initializer_list>
#include <memory>

using namespace xjext4;

struct Fixture
{
    WriteSession session{};
    uint64_t missing = 0;
    int bad_group = -1;

    static bool read(void *context, uint64_t offset, void *output, Size bytes)
    {
        auto &fixture = *static_cast<Fixture *>(context);
        const auto &volume = fixture.session.volume_;
        if (bytes == volume.descriptor_size_)
        {
            std::memset(output, 0, bytes);
            return true;
        }
        assert(bytes == volume.block_size_);
        const int group = int(offset / bytes) - 3;
        assert(group >= 0 && unsigned(group) < volume.groups_);
        if (group == fixture.bad_group) return false;
        std::memset(output, 0xff, bytes);
        uint64_t bit = fixture.missing - volume.first_data_block_ - uint64_t(group) * volume.blocks_per_group_;
        if (bit < volume.blocks_per_group_) static_cast<uint8_t *>(output)[bit / 8] &= ~(1U << (bit % 8));
        return true;
    }

    explicit Fixture(uint32_t size)
    {
        auto &v = session.volume_;
        v.ready_ = true;
        v.first_data_block_ = size == 1024;
        v.block_size_ = size;
        v.blocks_per_group_ = size * 8 - 8;
        v.groups_ = 8;
        v.blocks_ = uint64_t(v.blocks_per_group_) * v.groups_ - 3;
        v.bytes_ = v.blocks_ * size;
        v.inodes_ = 512;
        v.descriptor_size_ = 32;
        v.reader_ = read;
        v.context_ = this;
        assert(!session.configure_storage(nullptr));
        for (unsigned group = 0; group < v.groups_; ++group) session.groups_[group].bitmap = 3 + group;
    }

    void reset()
    {
        session.bit_clear(session.mapping_bits_);
        session.bit_clear(session.xattr_bits_);
        session.bitmap_group_ = ~0U;
        session.metadata_count_ = session.journal_blocks_ = session.journal_metadata_count_ = 0;
        bad_group = -1;
        missing = 0;
    }

    int check(uint64_t first, unsigned length, bool bulk)
    {
        if (bulk) return session.claim_mapping_extent(session.volume_, first, length);
        for (unsigned i = 0; i < length; ++i)
        {
            int error = session.claim_mapping_block(session.volume_, first + i);
            if (error) return error;
        }
        return 0;
    }
};

static void test(uint32_t size)
{
    auto fixture = std::make_unique<Fixture>(size);
    auto &f = *fixture;
    auto &s = f.session;
    auto &v = s.volume_;
    const uint64_t group = v.first_data_block_ + v.blocks_per_group_;
    for (bool bulk : {false, true})
    {
        for (uint64_t boundary : {group, uint64_t(32768), v.blocks_ - 128})
        {
            for (unsigned alignment = 0; alignment < 8; ++alignment)
            {
                const uint64_t first = boundary - 31 + alignment;
                const unsigned length = 71 + alignment;
                f.reset();
                // A stale ownership byte or xattr page must not reject a new epoch.
                assert(s.bit_set(s.xattr_bits_, first + 16));
                s.bit_clear(s.xattr_bits_);
                assert(!f.check(first, length, bulk));
                assert(!s.bit_test(s.mapping_bits_, first - 1));
                assert(!s.bit_test(s.mapping_bits_, first + length));
                for (unsigned i = 0; i < length; ++i) assert(s.bit_test(s.mapping_bits_, first + i));

                for (unsigned i = 0; i < length; ++i)
                {
                    const uint64_t conflict = first + i;
                    f.reset();
                    f.missing = conflict;
                    assert(f.check(first, length, bulk) == -EUCLEAN);
                    f.reset();
                    assert(s.bit_set(s.mapping_bits_, conflict));
                    assert(f.check(first, length, bulk) == -EUCLEAN);
                    f.reset();
                    assert(s.bit_set(s.xattr_bits_, conflict));
                    assert(f.check(first, length, bulk) == -EUCLEAN);
                    f.reset();
                    s.metadata_[0] = {conflict, 1, ~0U};
                    s.metadata_count_ = 1;
                    assert(f.check(first, length, bulk) == -EUCLEAN);
                    f.reset();
                    s.journal_metadata_[0] = conflict;
                    s.journal_metadata_count_ = 1;
                    assert(f.check(first, length, bulk) == -EUCLEAN);
                    f.reset();
                    s.journal_first_ = s.journal_last_ = s.journal_data_[0] = conflict;
                    s.journal_blocks_ = 1;
                    assert(f.check(first, length, bulk) == -EUCLEAN);
                }
            }
        }
        // Holes inside a fragmented journal's physical span remain usable.
        f.reset();
        s.journal_first_ = s.journal_data_[0] = 31;
        s.journal_last_ = s.journal_data_[1] = 256;
        s.journal_blocks_ = 2;
        assert(!f.check(32, 224, bulk));
        assert(f.check(40, 32, bulk) == -EUCLEAN);
        f.reset();
        f.bad_group = 1;
        assert(f.check(group - 40, 81, bulk) == -EIO);
        f.reset();
        assert(!f.check(v.blocks_ - 64, 64, bulk));
        f.reset();
        assert(f.check(v.blocks_ - 64, 65, bulk) == -EUCLEAN);
    }
}

int main()
{
    for (unsigned size : {1024, 2048, 4096}) test(size);
}
