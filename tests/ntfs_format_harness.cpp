// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/driver/fs/ntfs/mkfs.h"
#include "../OpenXJ380/driver/fs/ntfs/native.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

struct Disk
{
    FILE    *file;
    uint64_t bytes;
    bool     failed   = false;
    unsigned requests = 0, fail = 0, after_failure = 0;
    bool     request()
    {
        if (failed)
        {
            ++after_failure;
            return false;
        }
        if (++requests == fail)
        {
            failed = true;
            return false;
        }
        return true;
    }
    static bool read(void *opaque, uint64_t offset, void *output, size_t bytes)
    {
        auto &d = *static_cast<Disk *>(opaque);
        if (!d.request()) return false;
        assert(offset <= d.bytes && bytes <= d.bytes - offset);
        return !fseeko(d.file, off_t(offset), SEEK_SET) && fread(output, 1, bytes, d.file) == bytes;
    }
    static bool write(void *opaque, uint64_t offset, const void *input, size_t bytes)
    {
        auto &d = *static_cast<Disk *>(opaque);
        if (!d.request()) return false;
        assert(offset % 512 == 0 && bytes % 512 == 0 && offset <= d.bytes && bytes <= d.bytes - offset);
        return !fseeko(d.file, off_t(offset), SEEK_SET) && fwrite(input, 1, bytes, d.file) == bytes;
    }
    static bool flush(void *opaque)
    {
        auto &d = *static_cast<Disk *>(opaque);
        return d.request() && !fflush(d.file);
    }
};

int main(int argc, char **argv)
{
    assert(argc >= 3);
    std::string mode  = argv[1];
    uint64_t    bytes = argc > 3 ? std::strtoull(argv[3], nullptr, 0) * 1048576 : 64ULL << 20;
    FILE       *file  = std::fopen(argv[2], mode == "read" ? "rb" : "wb+");
    assert(file);
    Disk disk{file, bytes};
    if (mode != "read")
    {
        assert(!fseeko(file, off_t(bytes - 1), SEEK_SET) && std::fputc(0, file) != EOF);
        auto                  work = std::make_unique<xjntfs::mkfs::Workspace>();
        xjntfs::mkfs::Options options{0x123456789abcdef0ULL, 1700000000, 2048, nullptr};
        xjntfs::mkfs::Device  device{&disk, bytes, Disk::read, Disk::write, Disk::flush};
        xjntfs::mkfs::Status  status{};
        if (mode == "fault") disk.fail = unsigned(std::strtoul(argv[4], nullptr, 0));
        int error = xjntfs::mkfs::format(device, options, *work, status);
        if (mode == "fault")
        {
            assert(error < 0 && disk.failed && status.io_failed && !status.complete && !disk.after_failure);
            std::fclose(file);
            return 0;
        }
        assert(!error && status.complete && status.io_started && !status.io_failed);
        std::printf("formatted requests=%u\n", disk.requests);
    }
    auto volume = std::make_unique<xjntfs::Volume>();
    auto work   = std::make_unique<xjntfs::Workspace>();
    int  error  = volume->mount(Disk::read, &disk, bytes, *work);
    if (error) std::fprintf(stderr, "native mount error=%d\n", error);
    assert(!error);
    xjntfs::Inode root{};
    assert(!volume->root(root, *work));
    std::printf("native volume mount passed\n");
    std::fclose(file);
}
