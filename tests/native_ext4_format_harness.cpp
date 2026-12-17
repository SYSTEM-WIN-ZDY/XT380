// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/driver/fs/ext4/format.h"
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

struct File
{
    int fd;
    unsigned reads = 0, writes = 0, flushes = 0;
    xjext4::FormatGeometry *geometry = nullptr;
};

static bool read_file(void *context, uint64_t offset, void *bytes, size_t count)
{
    auto &file = *static_cast<File *>(context);
    ++file.reads;
    return pread(file.fd, bytes, count, off_t(offset)) == ssize_t(count);
}

static bool write_file(void *context, uint64_t offset, const void *bytes, size_t count)
{
    auto &file = *static_cast<File *>(context);
    ++file.writes;
    const auto *raw = static_cast<const uint8_t *>(bytes);
    size_t super_offset = offset == 0 ? 1024 : 0;
    if (file.geometry && count >= super_offset + 1024 && raw[super_offset + 0x38] == 0x53 &&
        raw[super_offset + 0x39] == 0xef && raw[super_offset + 0x3a] == 1)
        assert(file.geometry->metadata_durable && file.geometry->publication_started);
    return pwrite(file.fd, bytes, count, off_t(offset)) == ssize_t(count);
}

static bool flush_file(void *context)
{
    auto &file = *static_cast<File *>(context);
    ++file.flushes;
    return fsync(file.fd) == 0;
}

static void exercise(File &file, uint64_t bytes)
{
    file.geometry = nullptr;
    auto session = std::make_unique<xjext4::WriteSession>();
    auto work = std::make_unique<xjext4::WriteWorkspace>();
    xjext4::WriteDevice device{read_file, write_file, flush_file, &file, bytes, nullptr};
    int error = session->open(device, *work);
    if (error) std::fprintf(stderr, "native open error %d\n", error);
    assert(error == 0);
    xjext4::Inode inode;
    assert(session->create(2, "alpha", 0100644, 1000, 1000, 1730000001, inode) == 0);
    std::vector<uint8_t> content(12000);
    for (size_t i = 0; i < content.size(); ++i) content[i] = uint8_t((i * 71 + 31) % 251);
    xjext4::Size done = 0;
    assert(session->pwrite(inode.number, 0, content.data(), content.size(), 1730000002, done) == 0);
    assert(done == content.size());
    std::vector<uint8_t> read(content.size());
    assert(session->view().read_inode(inode.number, inode) == 0);
    assert(session->view().read(inode, 0, read.data(), read.size(), done) == 0 && done == read.size());
    assert(read == content);
    std::vector<uint8_t> attribute(600, 0x39);
    assert(session->set_xattr(inode.number, "user.formatted", attribute.data(), attribute.size(), 0, 1730000003) == 0);
    size_t required = 0;
    std::vector<uint8_t> check(600);
    assert(session->view().get_xattr(inode.number, "user.formatted", check.data(), check.size(), required) == 0);
    assert(required == check.size() && check == attribute);
    assert(session->truncate(inode.number, 20000, 1730000004) == 0);
    assert(session->truncate(inode.number, 4097, 1730000005) == 0);
    assert(session->rename(2, "alpha", 2, "format-proof", 1730000006) == 0);
    xjext4::Inode temporary;
    assert(session->create(2, "temporary", 0100600, 0, 0, 1730000007, temporary) == 0);
    assert(session->pwrite(temporary.number, 0, "delete me", 9, 1730000008, done) == 0 && done == 9);
    assert(session->unlink(2, "temporary", 1730000009) == 0);
    assert(session->close() == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    uint64_t mib = std::stoull(argv[2]), bytes = mib * 1024 * 1024;
    uint32_t journal = uint32_t(std::stoul(argv[3]));
    bool existing = std::string(argv[4]) == "exercise-existing";
    File file{open(argv[1], existing ? O_RDWR : O_RDWR | O_CREAT | O_TRUNC, 0600)};
    assert(file.fd >= 0 && (existing || ftruncate(file.fd, off_t(bytes)) == 0));
    xjext4::FormatOptions options{};
    for (unsigned i = 0; i < 16; ++i) options.uuid[i] = uint8_t(i + 1);
    options.time_seconds = 1730000000;
    options.journal_mib = journal;
    std::memcpy(options.label, "XJ380-NATIVE", 12);
    auto work = std::make_unique<xjext4::FormatWorkspace>();
    xjext4::FormatGeometry geometry{};
    file.geometry = &geometry;
    xjext4::Ext4FormatDevice device{&file, read_file, write_file, flush_file, bytes};
    if (!existing)
    {
        assert(xjext4::plan_format(device, options, *work, geometry) == 0);
        assert(file.reads == 0 && file.writes == 0 && file.flushes == 0);
        assert(geometry.free_blocks && geometry.inodes > 11);
        assert(!geometry.metadata_durable && !geometry.publication_started && !geometry.primary_attempted);
    }
    int error = existing ? 0 : xjext4::format(device, options, *work, geometry);
    std::printf("format result %d: %u groups, %u GDT blocks, free %u/%u; %u writes/%u flushes\n",
                error, geometry.groups, geometry.gdt_blocks, geometry.free_blocks, geometry.blocks,
                file.writes, file.flushes);
    assert(error == 0 && (existing || (geometry.metadata_durable && geometry.primary_attempted)));
    if (std::string(argv[4]) == "exercise" || existing) exercise(file, bytes);
    assert(close(file.fd) == 0);
}
