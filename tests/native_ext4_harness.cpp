// SPDX-License-Identifier: Apache-2.0
// Host-only fixture reader for the production, allocation-free filesystem parser.
#include "../OpenXJ380/driver/fs/ext4/native.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

struct Device
{
    std::vector<uint8_t> bytes;
    size_t reads = 0;
    size_t fail_after = size_t(-1);
    size_t largest_read = 0;
};

static bool read_device(void *context, uint64_t offset, void *output, xjext4::Size length)
{
    auto &device = *static_cast<Device *>(context);
    if (++device.reads > device.fail_after) return false;
    device.largest_read = std::max(device.largest_read, length);
    if (offset > device.bytes.size() || length > device.bytes.size() - offset) std::abort();
    std::memcpy(output, device.bytes.data() + offset, length);
    return true;
}

static int locate(xjext4::Volume &volume, const char *path, xjext4::Inode &inode)
{
    int error = volume.read_inode(2, inode);
    if (error) return error;
    std::string name;
    for (const char *p = path;; ++p)
    {
        if (*p == '/' || !*p)
        {
            if (!name.empty())
            {
                xjext4::Inode child;
                error = volume.lookup(inode, name.c_str(), child);
                if (error) return error;
                inode = child;
                name.clear();
            }
            if (!*p) return 0;
        }
        else name += *p;
    }
}

int main(int argc, char **argv)
{
    if (argc < 3) return 64;
    std::ifstream source(argv[1], std::ios::binary);
    if (!source) return 66;
    Device device;
    device.bytes.assign(std::istreambuf_iterator<char>(source), {});
    xjext4::Volume volume;
    volume.reset();
    int error = volume.mount(read_device, &device, device.bytes.size());
    if (std::string(argv[2]) == "mount")
    {
        std::printf("%d\n", error);
        return 0;
    }
    if (error)
    {
        std::fprintf(stderr, "mount: %d\n", error);
        return 2;
    }
    xjext4::Inode inode;
    error = locate(volume, argc > 3 ? argv[3] : "/", inode);
    if (error)
    {
        std::fprintf(stderr, "lookup: %d\n", error);
        return 3;
    }
    std::string command(argv[2]);
    if (command == "stat")
    {
        std::printf("%u %o %u %llu %llu %u\n", inode.number, inode.mode, inode.links,
                    static_cast<unsigned long long>(inode.size),
                    static_cast<unsigned long long>(inode.blocks_512), inode.flags);
        return 0;
    }
    if (command == "list")
    {
        error = volume.list_directory(inode, [](void *, const char *name, uint32_t, uint8_t) -> int {
            std::puts(name);
            return 0;
        }, nullptr);
    }
    else if (command == "cat" || command == "batch-cat" || command == "read" || command == "fail-read")
    {
        if (command == "fail-read") device.fail_after = device.reads;
        uint64_t offset = argc > 4 ? std::strtoull(argv[4], nullptr, 0) : 0;
        uint64_t remaining = argc > 5 ? std::strtoull(argv[5], nullptr, 0) : inode.size;
        bool batched = command == "batch-cat";
        device.largest_read = 0;
        std::vector<uint8_t> buffer(batched ? 1024 * 1024 : 4096);
        while (remaining)
        {
            xjext4::Size got = 0;
            error = volume.read(inode, offset, buffer.data(), std::min<uint64_t>(remaining, buffer.size()), got,
                                 batched ? xjext4::kMaximumReadBlocks : 1);
            if (error || !got) break;
            std::fwrite(buffer.data(), 1, got, stdout);
            offset += got;
            remaining -= got;
        }
        if (command == "fail-read")
        {
            std::printf("%d\n", error);
            return error == -EIO ? 0 : 5;
        }
        if (batched && !error) std::fprintf(stderr, "%zu\n", device.largest_read);
    }
    else return 64;
    if (error)
    {
        std::fprintf(stderr, "operation: %d\n", error);
        return 4;
    }
    return 0;
}
