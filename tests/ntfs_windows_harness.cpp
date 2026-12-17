// SPDX-License-Identifier: Apache-2.0
// Hosted adapter for real Windows-created images. The linked driver is unchanged.
#include "write.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

struct Image
{
    int      fd;
    uint64_t bytes;
    unsigned reads = 0, writes = 0, flushes = 0;
};

static bool read_image(void *context, uint64_t offset, void *output, size_t length)
{
    auto &image = *static_cast<Image *>(context);
    ++image.reads;
    if (offset > image.bytes || length > image.bytes - offset) return false;
    return pread(image.fd, output, length, off_t(offset)) == ssize_t(length);
}

static bool write_image(void *context, uint64_t offset, const void *input, size_t length)
{
    auto &image = *static_cast<Image *>(context);
    ++image.writes;
    if (offset > image.bytes || length > image.bytes - offset) return false;
    return pwrite(image.fd, input, length, off_t(offset)) == ssize_t(length);
}

static bool flush_image(void *context)
{
    auto &image = *static_cast<Image *>(context);
    ++image.flushes;
    return fsync(image.fd) == 0;
}

static void json(const std::string &value)
{
    putchar('"');
    for (unsigned char c : value)
    {
        if (c == '"' || c == '\\')
        {
            putchar('\\');
            putchar(c);
        }
        else if (c < 32)
            printf("\\u%04x", c);
        else
            putchar(c);
    }
    putchar('"');
}

static int manifest(xjntfs::Volume &volume, xjntfs::Workspace &work, const xjntfs::Inode &directory,
                    const std::string &prefix, unsigned depth = 0)
{
    if (depth > 8) return -1;
    std::vector<xjntfs::DirectoryEntry> entries;
    auto                                collect = [](void *context, const xjntfs::DirectoryEntry &entry) -> int {
        static_cast<std::vector<xjntfs::DirectoryEntry> *>(context)->push_back(entry);
        return 0;
    };
    int error = volume.list_directory(directory, collect, &entries, work);
    if (error) return error;
    for (const auto &entry : entries)
    {
        if (prefix.empty() && (entry.name[0] == '$' || !strcmp(entry.name, "System Volume Information"))) continue;
        xjntfs::Inode inode;
        error = volume.read_inode(entry.reference, inode, work);
        if (error) return error;
        std::string name = prefix + entry.name;
        printf("{\"event\":\"entry\",\"path\":");
        json(name);
        printf(",\"directory\":%s,\"size\":%llu}\n", inode.directory ? "true" : "false",
               (unsigned long long)inode.size);
        if (inode.directory)
        {
            error = manifest(volume, work, inode, name + "/", depth + 1);
            if (error) return error;
        }
    }
    return 0;
}

static int interop(xjntfs::WriteSession &writer, xjntfs::Volume &volume, xjntfs::Workspace &work)
{
    xjntfs::Inode root, file, directory;
    int           error = volume.root(root, work);
    auto          step  = [&](const char *name, int result) -> bool {
        printf("{\"event\":\"step\",\"name\":\"%s\",\"result\":%d}\n", name, result);
        error = result;
        return result == 0;
    };
    constexpr uint64_t time = 134000000000000000ULL;
    if (error || !step("create", writer.create(root, "new.txt", false, time, file))) return error;
    if (!step("mkdir", writer.create(root, "newdir", true, time, directory))) return error;
    if (!step("lookup", volume.lookup(root, "data.bin", file, work))) return error;
    std::vector<uint8_t> data(6000, 0xb6);
    size_t               done;
    if (!step("pwrite", writer.pwrite(file, 14000, data.data(), data.size(), time, done))) return error;
    if (done != data.size()) return -1;
    if (!step("shrink", writer.resize(file, 17, time))) return error;
    if (!step("grow", writer.resize(file, 20000, time))) return error;
    if (!step("move", writer.rename(root, "data.bin", directory, "moved.bin"))) return error;
    if (!step("move-back", writer.rename(directory, "moved.bin", root, "Renamed-中文.bin"))) return error;
    if (!step("rmdir", writer.unlink(root, "newdir"))) return error;
    if (!step("create-scratch", writer.create(root, "scratch.txt", false, time, file))) return error;
    if (!step("unlink", writer.unlink(root, "scratch.txt"))) return error;
    return step("sync", writer.sync()) ? 0 : error;
}

int main(int argc, char **argv)
{
    if (argc != 3) return 1;
    bool        readonly = !strcmp(argv[2], "manifest");
    int         fd       = open(argv[1], (readonly ? O_RDONLY : O_RDWR) | O_NOFOLLOW);
    struct stat metadata;
    if (fd < 0 || fstat(fd, &metadata) || !S_ISREG(metadata.st_mode) || metadata.st_size < 4096 ||
        uint64_t(metadata.st_size) > 128ULL * 1024 * 1024)
        return 1;
    Image   image   = {fd, uint64_t(metadata.st_size)};
    auto    volume  = std::make_unique<xjntfs::Volume>();
    auto    work    = std::make_unique<xjntfs::Workspace>();
    auto    storage = std::make_unique<xjntfs::WriteWorkspace>();
    auto    writer  = std::make_unique<xjntfs::WriteSession>();
    uint8_t boot[512];
    if (!read_image(&image, 0, boot, sizeof(boot))) return 1;
    unsigned sector = boot[11] | unsigned(boot[12]) << 8;
    int      error  = readonly ? volume->mount(read_image, &image, image.bytes, *work)
                               : writer->open({read_image, write_image, flush_image, &image, image.bytes, sector}, *volume,
                                              *work, *storage);
    printf("{\"event\":\"open\",\"result\":%d}\n", error);
    if (!error)
    {
        if (!strcmp(argv[2], "interop"))
            error = interop(*writer, *volume, *work);
        else if (strcmp(argv[2], "recover") && !readonly)
            error = -1;
        if (!error)
        {
            xjntfs::Inode root;
            error = volume->root(root, *work);
            if (!error) error = manifest(*volume, *work, root, "");
        }
    }
    printf("{\"event\":\"result\",\"result\":%d,\"reads\":%u,\"writes\":%u,\"flushes\":%u}\n", error, image.reads,
           image.writes, image.flushes);
    close(fd);
    return error ? 2 : 0;
}
