// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/driver/fs/ext4/crc32c.h"
#include <assert.h>
#include <stdio.h>

// Independent bit-at-a-time oracle, also used before the table optimization.
static uint32_t reference(uint32_t state, const uint8_t *bytes, size_t length)
{
    for (size_t index = 0; index < length; ++index)
    {
        state ^= bytes[index];
        for (unsigned bit = 0; bit < 8; ++bit)
            state = (state >> 1) ^ ((state & 1U) ? 0x82f63b78U : 0);
    }
    return state;
}

int main()
{
    using xjext4::detail::crc32c_update;
    const uint8_t vector[] = "123456789";
    assert(crc32c_update(0xffffffffU, vector, 9) == 0x1cf96d7cU);
    assert(crc32c_update(0x71983fa4U, nullptr, 0) == 0x71983fa4U);

    for (unsigned bit = 0; bit <= 32; ++bit)
    {
        uint32_t seed = bit < 32 ? uint32_t(1) << bit : 0xffffffffU;
        for (unsigned value = 0; value < 256; ++value)
        {
            uint8_t byte = uint8_t(value);
            assert(crc32c_update(seed, &byte, 1) == reference(seed, &byte, 1));
        }
    }

    // Isolate all 256 entries in each of the eight byte positions.
    for (unsigned lane = 0; lane < 8; ++lane)
    {
        uint8_t input[8] = {};
        for (unsigned value = 0; value < 256; ++value)
        {
            input[lane] = uint8_t(value);
            assert(crc32c_update(0, input, sizeof(input)) == reference(0, input, sizeof(input)));
        }
    }

    uint8_t bytes[8192 + 17];
    uint32_t random = 0xc038dca9U;
    for (auto &byte : bytes)
    {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        byte = uint8_t(random);
    }
    // Put each tail against the ASan red zone. Check every seed bit through
    // zero, one and multiple complete slices as well as the scalar remainder.
    for (size_t length = 0; length <= 64; ++length)
    {
        const uint8_t *input = bytes + sizeof(bytes) - length;
        for (unsigned bit = 0; bit < 32; ++bit)
        {
            uint32_t seed = uint32_t(1) << bit;
            assert(crc32c_update(seed, input, length) == reference(seed, input, length));
        }
    }
    const size_t lengths[] = {0, 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 63, 64, 127, 128,
                              255, 256, 511, 512, 1023, 1024, 2047, 2048, 4095, 4096, 4097, 8192};
    for (size_t offset = 0; offset < 17; ++offset)
    {
        for (size_t length : lengths)
        {
            const uint8_t *input = bytes + offset;
            const uint32_t seeds[] = {0, 0xffffffffU, 0x80000000U, random ^ uint32_t(length + offset)};
            for (uint32_t seed : seeds)
            {
                uint32_t expected = reference(seed, input, length);
                assert(crc32c_update(seed, input, length) == expected);
                // ext4/JBD2 checksum successive fields, including zeroed
                // checksum slots and arbitrary filesystem UUID-derived seeds.
                size_t middle = length / 2;
                uint32_t first = crc32c_update(seed, input, middle);
                assert(crc32c_update(first, input + middle, length - middle) == expected);
            }
        }
    }
    uint32_t bytewise = 0x158692cbU;
    for (const uint8_t &byte : bytes)
        bytewise = crc32c_update(bytewise, &byte, 1);
    assert(bytewise == reference(0x158692cbU, bytes, sizeof(bytes)));
    puts("CRC32C vectors, arbitrary seeds, unaligned spans and chained updates passed");
}
