// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/kernel/installer/source_media.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

static std::vector<uint8_t> load(const char *path)
{
    std::ifstream stream(path, std::ios::binary);
    assert(stream);
    return {std::istreambuf_iterator<char>(stream), {}};
}

struct Device
{
    std::ifstream stream;
    uint64_t      bytes;
    unsigned      calls = 0;
    bool          fail  = false;
};

static bool read_device(void *opaque, uint64_t offset, void *output, size_t bytes)
{
    auto &device = *static_cast<Device *>(opaque);
    ++device.calls;
    assert(bytes && offset <= device.bytes && bytes <= device.bytes - offset);
    if (device.fail) return false;
    device.stream.clear();
    device.stream.seekg(offset);
    device.stream.read(static_cast<char *>(output), bytes);
    return bool(device.stream);
}

int main(int argc, char **argv)
{
    assert(argc == 10);
    auto   catalog = load(argv[1]);
    Device device;
    device.stream.open(argv[2], std::ios::binary | std::ios::ate);
    assert(device.stream);
    device.bytes                    = uint64_t(device.stream.tellg());
    uint64_t                 offset = std::stoull(argv[6]), volume_bytes = std::stoull(argv[7]);
    xjinstaller::StreamIndex index;
    int admitted = xjinstaller::stream_index_validate(catalog.data(), catalog.size(), volume_bytes, index);
    if (std::string(argv[8]) == "reject-index")
    {
        assert(admitted < 0);
        std::puts("rejected malformed file catalog");
        return 0;
    }
    assert(admitted == 0);
    assert(index.version == 3 && index.extent_count == 3);
    auto media  = std::make_unique<installer::SourceMedia>();
    int  result = media->open(read_device, &device, device.bytes, offset, volume_bytes, index);
    if (std::string(argv[8]) == "reject")
    {
        assert(result < 0);
        std::printf("rejected malformed carrier: %d\n", result);
        return 0;
    }
    assert(result == 0);
    assert(media->is_iso() == (std::string(argv[9]) == "iso"));
    uint64_t logical = 0;
    for (unsigned file = 0; file < 3; ++file)
    {
        auto                 expected = load(argv[3 + file]);
        std::vector<uint8_t> observed(expected.size());
        for (size_t at = 0; at < expected.size();)
        {
            size_t amount = expected.size() - at;
            if (amount > 7919) amount = 7919;
            unsigned identity  = 99;
            uint64_t within    = 0;
            size_t   available = 0;
            assert(xjinstaller::stream_index_file_location(index, logical + at, amount, identity, within, available) ==
                   0);
            assert(identity == file && within == at && available == amount);
            assert(media->read(file, at, observed.data() + at, amount) == 0);
            at += amount;
        }
        assert(observed == expected);
        assert(media->read(file, expected.size(), observed.data(), 1) < 0);
        logical += expected.size();
    }
    assert(logical == index.data_bytes);
    uint64_t physical  = 0;
    size_t   available = 0;
    assert(xjinstaller::stream_index_location(index, 0, 1, physical, available) < 0);
    unsigned file = 0;
    assert(xjinstaller::stream_index_file_location(index, logical, 1, file, physical, available) < 0);
    uint8_t byte;
    device.fail = true;
    assert(media->read(0, 0, &byte, 1) < 0);
    assert(device.calls < 200000);
    std::printf("file source %s passed: %llu bytes, %u reads\n", argv[9], (unsigned long long)logical, device.calls);
}
