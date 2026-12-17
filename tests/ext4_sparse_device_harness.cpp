// SPDX-License-Identifier: Apache-2.0
// Verify the crash oracle before it is used to judge filesystem recovery.
#include "ext4_sparse_test_device.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

using ext4_sparse_test::Device;

static uint8_t value(Device &device, uint64_t offset)
{
    uint8_t byte = 0;
    assert(Device::read(&device, offset, &byte, 1));
    return byte;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    for (unsigned model = 0; model < 7; ++model)
    {
        Device device(argv[1]);
        const uint8_t first = 0x77, second = 0x99;
        if (model == 6) device.write_through = true;
        assert(Device::write(&device, 0, &first, 1));
        if (model == 1) assert(Device::flush(&device));
        if (model == 2 || model == 3)
        {
            device.fail_at = 1;
            device.failed_persists = model == 3;
            assert(!Device::write(&device, 100, &second, 1));
        }
        if (model == 4 || model == 5)
        {
            device.fail_at = 1;
            device.failed_persists = model == 5;
            assert(!Device::flush(&device));
        }
        device.crash();
        assert(value(device, 0) == ((model == 1 || model == 5 || model == 6) ? first : 0x11));
        // In write-back mode a failed write that landed must not promote an
        // unrelated prior dirty byte in the same 4 KiB host-overlay page.
        assert(value(device, 100) == (model == 3 ? second : 0x11));
        const std::string output = std::string(argv[2]) + "/model-" + std::to_string(model) + ".delta";
        device.save_durable(output.c_str());
    }
    Device high(argv[1]);
    constexpr uint64_t offset = (1ULL << 32) + 4096;
    const uint8_t byte = 0xAB;
    assert(Device::write(&high, offset, &byte, 1) && Device::flush(&high));
    high.crash();
    assert(value(high, offset) == byte && value(high, offset + 1) == 0);
    std::array<uint8_t, 8> output{};
    assert(!Device::read(&high, high.bytes - 4, output.data(), output.size()));
    assert(!Device::write(&high, UINT64_MAX - 1, output.data(), output.size()));
    const std::string path = std::string(argv[2]) + "/host-offset-64bit.delta";
    high.save_durable(path.c_str());
    std::puts("sparse device persistence, failed-write isolation and 64-bit byte offsets passed");
}
