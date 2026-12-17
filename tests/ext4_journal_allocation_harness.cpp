// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>

#include "bitmap_range.inc"

struct Fixture
{
    // Start at block 1 and deliberately use non-byte-aligned group sizes.
    struct { uint64_t first_data_block_, blocks_, blocks_per_group_; } volume_{1, 55, 19};
    struct { uint64_t bitmap; } groups_[3]{{0}, {1}, {2}};
    static constexpr uint32_t size = 3;
    uint8_t bytes[3][size]{};
    uint64_t journal_data_[54]{}, journal_metadata_[1]{};
    uint64_t journal_first_ = 0, journal_last_ = 0;
    uint32_t journal_blocks_ = 0, journal_metadata_count_ = 0;
    int failed_group = -1;

    static bool overlay_read(Fixture *self, uint64_t address, uint8_t *out, uint32_t length)
    {
        assert(length == size && address % size == 0 && address / size < 3);
        if (int(address / size) == self->failed_group) return false;
        std::memcpy(out, self->bytes[address / size], size);
        return true;
    }

    void toggle(unsigned block)
    {
        const unsigned bit = (block - 1) % 19;
        bytes[(block - 1) / 19][bit / 8] ^= uint8_t(1U << (bit % 8));
    }

    int check()
    {
        uint8_t bitmap[size];
#include "journal_allocation.inc"
        return 0;
    }
};

int main()
{
    // Only the requested bits are set. Every missing bit must reject the log,
    // including partial bytes, group transitions and the final short group.
    for (unsigned first = 1; first <= 54; ++first)
    {
        Fixture fixture;
        fixture.journal_first_ = first;
        for (unsigned last = first; last <= 54; ++last)
        {
            fixture.journal_last_ = last;
            fixture.journal_data_[fixture.journal_blocks_++] = last;
            fixture.toggle(last);
            assert(fixture.check() == 0);
            for (unsigned missing = first; missing <= last; ++missing)
            {
                fixture.toggle(missing);
                assert(fixture.check() == -EUCLEAN);
                fixture.toggle(missing);
            }
        }
    }

    Fixture fragmented;
    fragmented.journal_first_ = 4;
    fragmented.journal_last_ = 54;
    fragmented.journal_data_[0] = 54;
    fragmented.journal_data_[1] = 4;
    fragmented.journal_blocks_ = 2;
    fragmented.journal_metadata_[0] = 24;
    fragmented.journal_metadata_count_ = 1;
    fragmented.toggle(4);
    fragmented.toggle(54);
    assert(fragmented.check() == -EUCLEAN);
    fragmented.toggle(24);
    assert(fragmented.check() == 0);
    fragmented.failed_group = 2;
    assert(fragmented.check() == -EUCLEAN);
    fragmented.failed_group = -1;
    fragmented.toggle(4);
    assert(fragmented.check() == -EUCLEAN);
}
