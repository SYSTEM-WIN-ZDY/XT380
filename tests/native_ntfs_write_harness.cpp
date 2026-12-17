// SPDX-License-Identifier: Apache-2.0
// Original crash/fault model. Only caller-selected disposable host images are saved.
#include "native.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

struct Storage
{
    std::vector<uint8_t> visible, durable;
    unsigned             reads = 0, writes = 0, flushes = 0;
    unsigned             fail_read = 0, fail_write = 0, fail_flush = 0;
};

static bool read_image(void *context, uint64_t offset, void *output, size_t length)
{
    auto &storage = *static_cast<Storage *>(context);
    if (offset > storage.visible.size() || length > storage.visible.size() - offset) std::abort();
    if (++storage.reads == storage.fail_read) return false;
    memcpy(output, storage.visible.data() + offset, length);
    return true;
}

static bool write_image(void *context, uint64_t offset, const void *input, size_t length)
{
    auto &storage = *static_cast<Storage *>(context);
    if (offset > storage.visible.size() || length > storage.visible.size() - offset || (offset | length) % 512)
        std::abort();
    if (++storage.writes == storage.fail_write)
    {
        memcpy(storage.visible.data() + offset, input, length / 2); // Torn sector is allowed on failure.
        return false;
    }
    memcpy(storage.visible.data() + offset, input, length);
    return true;
}

static bool flush_image(void *context)
{
    auto &storage = *static_cast<Storage *>(context);
    if (++storage.flushes == storage.fail_flush) return false;
    storage.durable = storage.visible;
    return true;
}

int main(int argc, char **argv)
{
    if (argc < 7) return 1;
    FILE *file = fopen(argv[1], "rb");
    if (!file) return 1;
    fseeko(file, 0, SEEK_END);
    size_t size = size_t(ftello(file));
    fseeko(file, 0, SEEK_SET);
    if (size > 128 * 1024 * 1024) return 1;
    Storage storage;
    storage.visible.resize(size);
    if (fread(storage.visible.data(), 1, size, file) != size) return 1;
    fclose(file);
    storage.durable      = storage.visible;
    auto          volume = std::make_unique<xjntfs::Volume>();
    auto          work   = std::make_unique<xjntfs::Workspace>();
    int           error  = volume->mount(read_image, &storage, size, *work);
    xjntfs::Inode root, inode;
    if (!error) error = volume->root(root, *work);
    if (!error) error = volume->lookup(root, argv[2], inode, *work);
    bool readonly = !strcmp(argv[6], "readonly");
    if (!error && !readonly) error = volume->enable_overwrite(write_image, flush_image, *work);
    if (error)
    {
        printf("{\"setup\":%d}\n", error);
        return 0;
    }
    storage.reads = storage.writes = storage.flushes = 0;
    if (!strncmp(argv[6], "read:", 5)) storage.fail_read = unsigned(strtoul(argv[6] + 5, nullptr, 10));
    if (!strncmp(argv[6], "write:", 6)) storage.fail_write = unsigned(strtoul(argv[6] + 6, nullptr, 10));
    if (!strncmp(argv[6], "flush:", 6)) storage.fail_flush = unsigned(strtoul(argv[6] + 6, nullptr, 10));
    uint64_t offset = strtoull(argv[3], nullptr, 0);
    size_t   length = size_t(strtoull(argv[4], nullptr, 0));
    if (length > xjntfs::MaxOverwrite + 1) return 1;
    std::vector<uint8_t> input(length, uint8_t(strtoul(argv[5], nullptr, 0)));
    size_t               completed = 0;
    error                          = volume->overwrite(inode, offset, input.data(), length, completed, *work);
    unsigned before                = storage.reads + storage.writes + storage.flushes;
    int      retry = 0, sync = 0, read = 0;
    if (!readonly && !volume->writable())
    {
        size_t ignored = 0;
        retry          = volume->overwrite(inode, offset, input.data(), length, ignored, *work);
        sync           = volume->sync();
        uint8_t byte;
        read = volume->read(inode, 0, &byte, 1, ignored, *work);
    }
    bool        quiet = before == storage.reads + storage.writes + storage.flushes;
    // The failure model covers both lost volatile writes and the worst case
    // where an uncertain write reached media despite a failed flush/sector I/O.
    bool        persist_uncertain = argc > 7 && !strcmp(argv[7], "persist");
    const auto &saved             = persist_uncertain ? storage.visible : storage.durable;
    file                          = fopen(argv[1], "wb");
    if (!file || fwrite(saved.data(), 1, saved.size(), file) != saved.size()) return 1;
    fclose(file);
    printf("{\"result\":%d,\"completed\":%zu,\"reads\":%u,\"writes\":%u,\"flushes\":%u,"
           "\"retry\":%d,\"sync\":%d,\"read\":%d,\"quiet\":%s}\n",
           error, completed, storage.reads, storage.writes, storage.flushes, retry, sync, read,
           quiet ? "true" : "false");
    return 0;
}
