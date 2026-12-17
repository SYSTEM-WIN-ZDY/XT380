// SPDX-License-Identifier: Apache-2.0
// Binary-safe batch interface to the original hash implementation.
#include "../OpenXJ380/driver/fs/ext4/directory_index.h"
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

int main()
{
    xjext4::DirectoryHash hash;
    uint32_t seed[4] = {};
    assert(xjext4::directory_hash(6, seed, "x", 1, hash) == -EOPNOTSUPP);
    assert(xjext4::directory_hash(1, seed, nullptr, 1, hash) == -EINVAL);
    std::string too_long(256, 'x');
    assert(xjext4::directory_hash(1, seed, too_long.data(), too_long.size(), hash) == -EINVAL);
    unsigned version;
    std::string name;
    while (std::cin >> std::dec >> version >> std::hex >> seed[0] >> seed[1] >> seed[2] >> seed[3] >> name)
    {
        std::vector<char> bytes;
        if (name != "-")
        {
            assert(name.size() % 2 == 0);
            for (size_t index = 0; index < name.size(); index += 2)
            {
                auto digit = [](char value) -> unsigned
                { assert((value >= '0' && value <= '9') || (value >= 'a' && value <= 'f'));
                  return value <= '9' ? unsigned(value - '0') : unsigned(value - 'a' + 10); };
                bytes.push_back(char((digit(name[index]) << 4) | digit(name[index + 1])));
            }
        }
        int error = xjext4::directory_hash(uint8_t(version), seed, bytes.data(), bytes.size(), hash);
        std::cout << std::dec << error << ' ' << std::hex << std::setfill('0') << std::setw(8) << hash.major << ' '
                  << std::setw(8) << hash.minor << '\n';
    }
}
