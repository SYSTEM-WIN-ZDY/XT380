// SPDX-License-Identifier: Apache-2.0
// Hosted adapter for the actual freestanding NTFS reader; never opens writable.
#include "native.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

struct Image
{
    FILE    *file;
    uint64_t bytes;
    unsigned calls = 0;
};

static bool read_image(void *context, uint64_t offset, void *output, size_t length)
{
    auto &image = *static_cast<Image *>(context);
    if (offset > image.bytes || length > image.bytes - offset || ++image.calls > 1000000) std::abort();
    return fseeko(image.file, off_t(offset), SEEK_SET) == 0 && fread(output, 1, length, image.file) == length;
}

static int fail(const char *stage, int error)
{
    fprintf(stderr, "ERROR %s %d\n", stage, error);
    return 2;
}

int main(int argc, char **argv)
{
    if (argc < 3) return 1;
    FILE *file = fopen(argv[1], "rb");
    if (!file) return 1;
    fseeko(file, 0, SEEK_END);
    Image image  = {file, uint64_t(ftello(file))};
    auto  volume = std::make_unique<xjntfs::Volume>();
    auto  work   = std::make_unique<xjntfs::Workspace>();
    int   error  = volume->mount(read_image, &image, image.bytes, *work);
    if (error)
    {
        fclose(file);
        return fail("mount", error);
    }
    xjntfs::Inode inode;
    error = volume->root(inode, *work);
    if (error)
    {
        fclose(file);
        return fail("root", error);
    }
    std::string path     = argc > 3 ? argv[3] : "/";
    size_t      position = path[0] == '/' ? 1 : 0;
    while (!error && position < path.size())
    {
        size_t end = path.find('/', position);
        if (end == std::string::npos) end = path.size();
        std::string   name = path.substr(position, end - position);
        xjntfs::Inode next;
        if (!name.empty())
        {
            error = volume->lookup(inode, name.c_str(), next, *work);
            if (!error) inode = next;
        }
        position = end + 1;
    }
    if (error)
    {
        fclose(file);
        return fail("lookup", error);
    }
    if (!strcmp(argv[2], "list"))
    {
        auto visit = [](void *, const xjntfs::DirectoryEntry &entry) -> int {
            printf("%s\n", entry.name);
            return 0;
        };
        error = volume->list_directory(inode, visit, nullptr, *work);
    }
    else if (!strcmp(argv[2], "read"))
    {
        uint64_t offset = argc > 4 ? strtoull(argv[4], nullptr, 0) : 0;
        uint64_t length = argc > 5 ? strtoull(argv[5], nullptr, 0) : inode.size;
        if (length > 16 * 1024 * 1024)
        {
            fclose(file);
            return fail("limit", -1);
        }
        std::vector<uint8_t> output(size_t(length), 0xcc);
        size_t               completed = 0;
        error                          = volume->read(inode, offset, output.data(), output.size(), completed, *work);
        if (!error && completed) fwrite(output.data(), 1, completed, stdout);
    }
    else
        error = -1;
    fclose(file);
    return error ? fail("operation", error) : 0;
}
