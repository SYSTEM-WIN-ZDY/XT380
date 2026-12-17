// SPDX-License-Identifier: Apache-2.0
// Host-only original namespace tests. Linux tools are independent processes.
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace xjext4;

struct Device
{
    std::vector<uint8_t> current;
    std::vector<uint8_t> durable;
    size_t calls = 0;
    size_t writes = 0;
    size_t cut = std::numeric_limits<size_t>::max();
    bool write_through = false;
    bool failed_persists = false;
    uint64_t short_offset = std::numeric_limits<uint64_t>::max();
    size_t short_prefix = 0;
    bool short_seen = false;

    explicit Device(const std::vector<uint8_t> &bytes) : current(bytes), durable(bytes) {}
};

static bool read_device(void *context, uint64_t offset, void *data, Size bytes)
{
    auto &device = *static_cast<Device *>(context);
    if (offset > device.current.size() || bytes > device.current.size() - offset) return false;
    memcpy(data, device.current.data() + offset, bytes);
    return true;
}

static bool write_device(void *context, uint64_t offset, const void *data, Size bytes)
{
    auto &device = *static_cast<Device *>(context);
    if (offset > device.current.size() || bytes > device.current.size() - offset) return false;
    // The target block may be in the middle of a gathered checkpoint.
    if (!device.short_seen && offset <= device.short_offset && device.short_offset - offset < bytes)
    {
        Size prefix = device.short_offset - offset + device.short_prefix;
        assert(prefix < bytes);
        ++device.calls;
        ++device.writes;
        memcpy(device.current.data() + offset, data, prefix);
        memcpy(device.durable.data() + offset, data, prefix);
        device.short_seen = true;
        return false;
    }
    bool fail = device.calls++ == device.cut;
    ++device.writes;
    if (!fail || device.failed_persists)
    {
        memcpy(device.current.data() + offset, data, bytes);
        if (device.write_through || (fail && device.failed_persists))
            memcpy(device.durable.data() + offset, data, bytes);
    }
    return !fail;
}

static bool flush_device(void *context)
{
    auto &device = *static_cast<Device *>(context);
    bool fail = device.calls++ == device.cut;
    if (!fail || device.failed_persists) device.durable = device.current;
    return !fail;
}

static WriteDevice io(Device &device)
{
    return {read_device, write_device, flush_device, &device, device.current.size(), nullptr};
}

static void require(bool condition, const char *message)
{
    if (!condition) { std::cerr << message << '\n'; abort(); }
}

static int lookup(const WriteSession &session, uint32_t parent, const char *name, Inode &result)
{
    Inode directory;
    int error = session.view().read_inode(parent, directory);
    return error ? error : session.view().lookup(directory, name, result);
}

static Inode find(const WriteSession &session, uint32_t parent, const char *name)
{
    Inode result;
    require(lookup(session, parent, name, result) == 0, name);
    return result;
}

static bool missing(const WriteSession &session, uint32_t parent, const char *name)
{
    Inode result;
    return lookup(session, parent, name, result) == -ENOENT;
}

static void write_file(WriteSession &session, uint32_t number, const char *content, uint64_t seconds)
{
    Size completed = 0;
    require(session.pwrite(number, 0, content, strlen(content), seconds, completed) == 0 &&
            completed == strlen(content), "pwrite");
}

static std::string contents(const WriteSession &session, uint32_t number)
{
    Inode file;
    require(session.view().read_inode(number, file) == 0 && file.size <= 65536, "read inode contents");
    std::string result(size_t(file.size), '\0');
    Size completed = 0;
    require(session.view().read(file, 0, result.data(), result.size(), completed) == 0 && completed == result.size(),
            "read contents");
    return result;
}

static std::string repeated(const char *text, unsigned count)
{
    std::string result;
    while (count--) result += text;
    return result;
}

static void save_sparse(const std::string &path, const std::vector<uint8_t> &bytes)
{
    FILE *output = fopen(path.c_str(), "wb");
    require(output != nullptr, "open output image");
    for (size_t offset = 0; offset < bytes.size();)
    {
        size_t count = bytes.size() - offset;
        if (count > 4096) count = 4096;
        bool zero = true;
        for (size_t i = 0; i < count; ++i) zero &= bytes[offset + i] == 0;
        require(zero ? fseek(output, long(count), SEEK_CUR) == 0 :
                       fwrite(bytes.data() + offset, 1, count, output) == count, "write output image");
        offset += count;
    }
    require(ftruncate(fileno(output), off_t(bytes.size())) == 0, "size output image");
    require(fclose(output) == 0, "close output image");
}

static void fsck(const std::string &path, const std::vector<uint8_t> &bytes)
{
    save_sparse(path, bytes);
    pid_t process = fork();
    require(process >= 0, "fork e2fsck");
    if (!process)
    {
        int sink = open("/dev/null", O_WRONLY);
        if (sink >= 0) { dup2(sink, STDOUT_FILENO); dup2(sink, STDERR_FILENO); close(sink); }
        execlp("e2fsck", "e2fsck", "-fn", path.c_str(), static_cast<char *>(nullptr));
        _exit(127);
    }
    int status = 0;
    require(waitpid(process, &status, 0) == process, "wait e2fsck");
    if (!WIFEXITED(status) || WEXITSTATUS(status))
    {
        std::cerr << "e2fsck failed on " << path << " status=" << status << '\n';
        abort();
    }
}

static void normal(const std::vector<uint8_t> &original, const std::string &output)
{
    Device device(original);
    auto session = std::make_unique<WriteSession>();
    auto workspace = std::make_unique<WriteWorkspace>();
    require(session->open(io(device), *workspace) == 0, "normal open");
    constexpr uint64_t time = 1730000100;
    Inode a, b, file, replaced, sub, inside;
    require(session->create(2, "new-a", 0040755, 123, 456, time, a) == 0, "mkdir a");
    require(session->create(2, "new-b", 0040755, 123, 456, time, b) == 0, "mkdir b");
    require(session->create(a.number, "source", 0100640, 123, 456, time, file) == 0, "create file");
    require(file.uid == 123 && file.gid == 456 && file.links == 1 && !file.size, "new file metadata");
    write_file(*session, file.number, "namespace content", time + 1);
    require(session->create(b.number, "target", 0100644, 0, 0, time, replaced) == 0, "create victim");
    write_file(*session, replaced.number, "discarded content", time + 2);
    require(session->rename(a.number, "source", b.number, "target", time + 3) == 0, "cross rename overwrite");
    require(missing(*session, a.number, "source"), "old source removed");
    Inode renamed = find(*session, b.number, "target");
    require(renamed.number == file.number && renamed.mtime == time + 1 && renamed.ctime == time + 3 &&
            contents(*session, renamed.number) == "namespace content", "renamed inode metadata/data");
    require(session->view().read_inode(replaced.number, replaced) == -ENOENT, "replacement inode released");
    require(session->rename(b.number, "target", b.number, "longer-new-name", time + 4) == 0,
            "same-directory rename");
    require(session->create(b.number, "sub", 0040755, 0, 0, time, sub) == 0, "mkdir sub");
    require(session->create(sub.number, "inside", 0100600, 0, 0, time, inside) == 0, "create inside");
    require(session->create(a.number, "moved", 0040755, 0, 0, time, replaced) == 0, "mkdir empty replacement");
    require(session->rename(b.number, "sub", a.number, "moved", time + 5) == 0, "move directory");
    require(session->view().read_inode(replaced.number, replaced) == -ENOENT, "replaced directory freed");
    require(find(*session, sub.number, "..").number == a.number, "moved dotdot");
    size_t calls = device.calls;
    require(session->rename(2, "new-a", sub.number, "cycle", time) == -EINVAL, "reject descendant rename");
    require(device.calls == calls && !session->failed(), "cycle rejection has no writes/flush");
    require(session->unlink(a.number, "moved", time) == -ENOTEMPTY, "reject nonempty directory");
    require(device.calls == calls && !session->failed(), "nonempty rejection has no writes/flush");
    require(session->unlink(sub.number, "inside", time) == 0, "unlink inside");
    require(session->unlink(a.number, "moved", time) == 0, "rmdir moved");
    require(session->unlink(b.number, "longer-new-name", time) == 0, "unlink renamed file");
    require(session->unlink(2, "new-a", time) == 0, "rmdir a");
    require(session->unlink(2, "new-b", time) == 0, "rmdir b");

    Inode hard = find(*session, 2, "hard-source");
    uint64_t old_mtime = hard.mtime;
    require(hard.links == 2 && find(*session, 2, "hard-alias").number == hard.number, "fixture hard links");
    calls = device.calls;
    require(session->rename(2, "hard-source", 2, "hard-alias", time) == 0 && device.calls == calls &&
            find(*session, 2, "hard-source").number == hard.number &&
            find(*session, 2, "hard-alias").links == 2, "rename identical hard links is a no-op");
    require(session->unlink(2, "hard-source", time + 10) == 0, "unlink first hard link");
    hard = find(*session, 2, "hard-alias");
    require(hard.links == 1 && hard.mtime == old_mtime && hard.ctime == time + 10,
            "hard link counts and timestamps");
    require(session->unlink(2, "hard-alias", time + 11) == 0, "unlink last hard link");
    Inode symlink = find(*session, 2, "sym");
    require(symlink.links == 2 && find(*session, 2, "sym-alias").number == symlink.number,
            "fixture symlink hard links");
    old_mtime = symlink.mtime;
    require(session->rename(2, "sym", 2, "renamed-symlink", time + 12) == 0, "rename fast symlink");
    symlink = find(*session, 2, "renamed-symlink");
    require(symlink.mtime == old_mtime && symlink.ctime == time + 12, "rename symlink timestamps");
    require(session->unlink(2, "renamed-symlink", time + 13) == 0, "unlink symlink hard link");
    symlink = find(*session, 2, "sym-alias");
    require(symlink.links == 1 && symlink.mtime == old_mtime && symlink.ctime == time + 13,
            "symlink hard link metadata");
    require(session->unlink(2, "sym-alias", time) == 0, "unlink last fast symlink");

    std::vector<std::string> names;
    for (unsigned i = 0; i < 32; ++i)
    {
        names.push_back(std::string(190, char('a' + i % 26)) + std::to_string(i));
        require(session->create(2, names.back().c_str(), 0100600, 0, 0, time, file) == 0, "grow directory");
    }
    require(find(*session, 2, ".").size > session->view().block_size(), "directory grew");
    for (const std::string &name : names) require(session->unlink(2, name.c_str(), time) == 0, "remove long name");
    std::string maximum(255, 'z'), excessive(256, 'z');
    require(session->create(2, maximum.c_str(), 0100600, 0, 0, time, file) == 0, "255-byte name");
    require(session->unlink(2, maximum.c_str(), time) == 0, "unlink 255-byte name");
    calls = device.calls;
    require(session->create(2, excessive.c_str(), 0100600, 0, 0, time, file) == -ENAMETOOLONG,
            "reject 256-byte name");
    require(device.calls == calls, "long name rejected without writes/flush");
    require(session->close() == 0, "normal close");
    fsck(output, device.durable);
    std::cout << "namespace normal operations, directory growth and Linux fsck passed\n";
}

struct Scenario
{
    unsigned kind;
    uint32_t a;
    uint32_t b;
    uint32_t source;
    uint32_t target;
    uint32_t sub;
};

static Scenario scenario(WriteSession &session, unsigned kind)
{
    if (kind <= 1) return {kind, 0, 0, 0, 0, 0};
    Scenario result = {kind, find(session, 2, "dir-a").number, find(session, 2, "dir-b").number,
                       find(session, 2, "source").number, find(session, 2, "target").number, 0};
    if (kind == 4)
    {
        result.source = find(session, result.a, "file").number;
        result.target = find(session, result.b, "file").number;
    }
    if (kind == 5) result.sub = find(session, result.a, "sub").number;
    return result;
}

static int operation(WriteSession &session, const Scenario &test)
{
    Inode result;
    switch (test.kind)
    {
        case 0: return session.create(2, "crash-created", 0100644, 17, 19, 1730000500, result);
        case 1: return session.create(2, "crash-dir", 0040755, 17, 19, 1730000500, result);
        case 2: return session.unlink(2, "source", 1730000500);
        case 3: return session.rename(2, "source", 2, "target", 1730000500);
        case 4: return session.rename(test.a, "file", test.b, "file", 1730000500);
        case 5: return session.rename(test.a, "sub", test.b, "moved", 1730000500);
        case 6: return session.rename(2, "source", 2, "renamed", 1730000500);
    }
    return -EINVAL;
}

static void oracle(WriteSession &session, const Scenario &test)
{
    Inode result;
    if (test.kind <= 1)
    {
        int error = lookup(session, 2, test.kind ? "crash-dir" : "crash-created", result);
        require(error == 0 || error == -ENOENT, "create crash old/new name");
        if (!error)
        {
            require((result.mode & 0170000) == (test.kind ? 0040000 : 0100000) &&
                    result.links == (test.kind ? 2 : 1) && result.uid == 17 && result.gid == 19,
                    "create crash complete inode");
            if (test.kind) require(find(session, result.number, "..").number == 2, "mkdir crash dotdot");
        }
        return;
    }
    if (test.kind == 2)
    {
        int error = lookup(session, 2, "source", result);
        require(error == -ENOENT || (!error && result.number == test.source), "unlink crash old/new");
        if (!error) require(contents(session, result.number) == repeated("source payload", 130),
                            "unlink original data intact");
        return;
    }
    if (test.kind == 5)
    {
        bool old = !missing(session, test.a, "sub");
        bool moved = !missing(session, test.b, "moved");
        require(old != moved, "directory rename atomic names");
        result = find(session, moved ? test.b : test.a, moved ? "moved" : "sub");
        require(result.number == test.sub && find(session, result.number, "..").number == (moved ? test.b : test.a),
                "directory rename atomic dotdot");
        require(contents(session, find(session, result.number, "child").number) == "directory move contents",
                "directory rename contents intact");
        return;
    }
    if (test.kind == 6)
    {
        bool old = !missing(session, 2, "source");
        require(old != !missing(session, 2, "renamed"), "in-place rename has exactly one name");
        result = find(session, 2, old ? "source" : "renamed");
        require(result.number == test.source && contents(session, result.number) == repeated("source payload", 130),
                "in-place rename complete data");
        require(find(session, 2, "target").number == test.target, "in-place rename unrelated target intact");
        return;
    }
    uint32_t source_parent = test.kind == 4 ? test.a : 2;
    uint32_t target_parent = test.kind == 4 ? test.b : 2;
    const char *source_name = test.kind == 4 ? "file" : "source";
    const char *target_name = test.kind == 4 ? "file" : "target";
    bool old = !missing(session, source_parent, source_name);
    result = find(session, target_parent, target_name);
    require(result.number == (old ? test.target : test.source), "rename atomic overwritten target");
    const char *text = test.kind == 4 ? (old ? "cross target payload" : "cross source payload") :
                                      (old ? "target payload" : "source payload");
    unsigned count = test.kind == 4 ? (old ? 95 : 75) : (old ? 110 : 130);
    require(contents(session, result.number) == repeated(text, count), "rename target complete data");
    if (old) require(find(session, source_parent, source_name).number == test.source, "rename original source");
    else require(session.view().read_inode(test.target, result) == -ENOENT, "rename victim inode freed");
}

static void crash_prefixes(const std::vector<uint8_t> &original, unsigned kind, const std::string &output)
{
    size_t events = 0;
    {
        Device device(original);
        auto session = std::make_unique<WriteSession>();
        auto workspace = std::make_unique<WriteWorkspace>();
        require(session->open(io(device), *workspace) == 0, "count open");
        Scenario test = scenario(*session, kind);
        size_t first = device.calls;
        require(operation(*session, test) == 0, "count operation");
        require(session->close() == 0, "count close");
        events = device.calls - first;
    }
    size_t cases = 0;
    for (bool write_through : {false, true})
        for (bool persists : {false, true})
            for (size_t cut = 0; cut < events; ++cut)
            {
                Device device(original);
                device.write_through = write_through;
                device.failed_persists = persists;
                auto session = std::make_unique<WriteSession>();
                auto workspace = std::make_unique<WriteWorkspace>();
                require(session->open(io(device), *workspace) == 0, "fault open");
                Scenario test = scenario(*session, kind);
                device.cut = device.calls + cut;
                int error = operation(*session, test);
                if (!error) error = session->close();
                require(error == -EIO || error == 0, "fault must be an I/O error");
                if (session->failed())
                {
                    size_t calls = device.calls;
                    require(operation(*session, test) != 0 && session->sync() != 0 && session->close() != 0,
                            "failed session refuses mutation");
                    require(device.calls == calls, "failed session performs no additional I/O");
                }
                // A crash loses the volatile cache. A fresh session must finish
                // a committed transaction or retain the complete original state.
                device.current = device.durable;
                device.cut = std::numeric_limits<size_t>::max();
                session = std::make_unique<WriteSession>();
                require(session->open(io(device), *workspace) == 0, "recover namespace crash");
                oracle(*session, test);
                require(session->close() == 0, "recovered close");
                fsck(output, device.durable);
                ++cases;
            }
    std::cout << "namespace scenario " << kind << ": " << cases
              << " write/flush cut states recovered and Linux-fsck clean\n";
}

static void indexed_mutations(const std::vector<uint8_t> &original, const std::string &output)
{
    Device device(original);
    auto session = std::make_unique<WriteSession>();
    auto workspace = std::make_unique<WriteWorkspace>();
    require(session->open(io(device), *workspace) == 0, "indexed open");
    Inode root;
    require(session->view().read_inode(2, root) == 0 && (root.flags & 0x1000U), "fixture indexed root");
    Inode created;
    require(session->create(2, "created-indexed-file", 0100644, 17, 19, 1730000500, created) == 0,
            "indexed create");
    uint32_t number = created.number;
    write_file(*session, number, "indexed file contents", 1730000501);
    require(session->rename(2, "created-indexed-file", 2, "renamed-indexed-file", 1730000502) == 0,
            "indexed rename");
    require(missing(*session, 2, "created-indexed-file") &&
            find(*session, 2, "renamed-indexed-file").number == number &&
            contents(*session, number) == "indexed file contents", "indexed rename identity and payload");
    std::vector<std::string> names;
    for (unsigned i = 0; i < 40; ++i)
    {
        names.push_back(std::string(190, char('a' + i % 26)) + std::to_string(i));
        require(session->create(2, names.back().c_str(), 0100600, 0, 0, 1730000500, created) == 0,
                "indexed leaf growth/split");
    }
    for (const std::string &name : names)
        require(session->unlink(2, name.c_str(), 1730000503) == 0, "indexed unlink long name");
    require(session->unlink(2, "renamed-indexed-file", 1730000503) == 0, "indexed unlink file");
    root = find(*session, 2, ".");
    require((root.flags & 0x1000U) && !missing(*session, 2, "indexed-entry-0000"),
            "tree remains indexed and original entries survive");
    require(session->close() == 0, "indexed close");
    fsck(output, device.durable);
}

static uint32_t little32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

static void torn_root(const std::vector<uint8_t> &original, const std::string &output)
{
    uint32_t block_size = 1024U << little32(original.data() + 1024 + 0x18);
    uint32_t inode_bytes = uint32_t(original[1024 + 0x58]) | uint32_t(original[1024 + 0x59]) << 8;
    uint32_t first_data = little32(original.data() + 1024 + 0x14);
    const uint8_t *group = original.data() + uint64_t(first_data + 1) * block_size;
    uint64_t inode_table = little32(group + 8);
    if (little32(original.data() + 1024 + 0x60) & 0x80U) inode_table |= uint64_t(little32(group + 0x28)) << 32;
    uint64_t root_offset = inode_table * block_size + inode_bytes;
    const unsigned fields[] = {0xd, 0x7d, 0x83};
    for (unsigned field : fields)
    {
        Device device(original);
        auto session = std::make_unique<WriteSession>();
        auto workspace = std::make_unique<WriteWorkspace>();
        require(session->open(io(device), *workspace) == 0, "torn root open");
        device.short_offset = root_offset / block_size * block_size;
        device.short_prefix = size_t(root_offset % block_size) + field;
        // This flips the first ctime byte, guaranteeing the earliest prefix
        // invalidates the old root checksum rather than accidentally preserving it.
        uint64_t seconds = little32(original.data() + root_offset + 0xc) ^ 0x00ff00ffU;
        Inode created;
        require(session->create(2, "torn-root-created", 0100644, 17, 19, seconds, created) == -EIO &&
                device.short_seen && session->failed(), "inject short root inode checkpoint");
        device.current = device.durable;
        require(session->view().read_inode(2, created) == -EIO, "failed session quarantines reads");
        if (field == fields[0])
        {
            // A failed writer deliberately refuses further reads. Inspect the
            // torn inode with a fresh raw reader and the original clean
            // superblock, so journal-recovery flags cannot hide the checksum
            // failure. Keep the actual failed device intact for replay below.
            Device strict(original);
            memcpy(strict.current.data() + root_offset, device.durable.data() + root_offset, inode_bytes);
            Volume damaged = {};
            require(damaged.mount(read_device, &strict, strict.current.size()) == -EUCLEAN,
                    "raw torn root checksum is invalid");
        }
        session = std::make_unique<WriteSession>();
        require(session->open(io(device), *workspace) == 0, "bootstrap recovery repairs root inode");
        created = find(*session, 2, "torn-root-created");
        require(created.uid == 17 && created.gid == 19 && created.links == 1,
                "complete committed creation recovered");
        require(session->close() == 0, "torn root recovered close");
        fsck(output, device.durable);
    }
    std::cout << "root inode checksum/prefix checkpoint tears repaired before strict mount\n";
}

static void lazy_inodes(const std::vector<uint8_t> &original, const std::string &output)
{
    Device device(original);
    auto session = std::make_unique<WriteSession>();
    auto workspace = std::make_unique<WriteWorkspace>();
    require(session->open(io(device), *workspace) == 0, "lazy inode open");
    uint32_t inodes_per_group = little32(original.data() + 1024 + 0x28);
    bool crossed_group = false;
    for (unsigned index = 0; index < 70; ++index)
    {
        Inode result;
        std::string name = "lazy-inode-" + std::to_string(index);
        require(session->create(2, name.c_str(), 0100644, 0, 0, 1730000500, result) == 0,
                "create across lazy inode groups");
        crossed_group |= result.number > inodes_per_group;
    }
    require(crossed_group, "fixture crosses inode group");
    require(session->close() == 0, "lazy inode close");
    fsck(output, device.durable);
}

static void lazy_inode_crashes(const std::vector<uint8_t> &original, const std::string &output)
{
    Device device(original);
    auto session = std::make_unique<WriteSession>();
    auto workspace = std::make_unique<WriteWorkspace>();
    require(session->open(io(device), *workspace) == 0, "prepare lazy inode crash fixture");
    uint32_t block_size = session->view().block_size();
    uint32_t first_data = little32(original.data() + 1024 + 0x14);
    const uint8_t *descriptor = original.data() + uint64_t(first_data + 1) * block_size;
    uint32_t available = uint32_t(descriptor[0xe]) | uint32_t(descriptor[0xf]) << 8;
    for (uint32_t index = 0; index < available; ++index)
    {
        Inode result;
        std::string name = "fill-inode-group-" + std::to_string(index);
        require(session->create(2, name.c_str(), 0100600, 0, 0, 1730000500, result) == 0,
                "exhaust first inode group");
    }
    require(session->close() == 0, "close lazy inode crash fixture");
    const uint8_t *groups = device.durable.data() + uint64_t(first_data + 1) * block_size;
    require(!groups[0xe] && !groups[0xf] && (groups[64 + 0x12] & 1U),
            "next inode group remains uninitialized before crash test");
    crash_prefixes(device.durable, 0, output);
}

static void full_directory_rename(const std::vector<uint8_t> &original, const std::string &output)
{
    Device device(original);
    auto session = std::make_unique<WriteSession>();
    auto workspace = std::make_unique<WriteWorkspace>();
    require(session->open(io(device), *workspace) == 0, "full directory open");
    require(!session->view().free_blocks(), "fixture disk has zero free blocks");
    Inode root = find(*session, 2, ".");
    require(root.size == session->view().block_size(), "fixture directory has exactly one full block");
    std::vector<uint8_t> block(size_t(root.size));
    Size completed = 0;
    require(session->view().read(root, 0, block.data(), block.size(), completed) == 0 && completed == block.size(),
            "read full directory");
    for (size_t offset = 0; offset < block.size() - 12;)
    {
        uint16_t record = uint16_t(block[offset + 4]) | uint16_t(block[offset + 5]) << 8;
        uint16_t minimal = uint16_t((8U + block[offset + 6] + 3U) & ~3U);
        require(little32(block.data() + offset) && record == minimal, "fixture has no reusable directory slack");
        offset += record;
    }
    uint32_t number = find(*session, 2, "source").number;
    require(session->rename(2, "source", 2, "short", 1730000500) == 0, "in-place rename on full disk");
    require(missing(*session, 2, "source") && find(*session, 2, "short").number == number &&
            !session->view().free_blocks(), "full disk rename reuses record and allocation");
    require(session->close() == 0, "full directory close");
    fsck(output, device.durable);
}

int main(int argc, char **argv)
{
    require(argc == 4, "usage: harness input output normal|0..5");
    std::ifstream input(argv[1], std::ios::binary);
    require(bool(input), "open fixture");
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (std::string(argv[3]) == "normal") normal(bytes, argv[2]);
    else if (std::string(argv[3]) == "indexed") indexed_mutations(bytes, argv[2]);
    else if (std::string(argv[3]) == "torn-root") torn_root(bytes, argv[2]);
    else if (std::string(argv[3]) == "lazy-inodes") lazy_inodes(bytes, argv[2]);
    else if (std::string(argv[3]) == "lazy-inode-crash") lazy_inode_crashes(bytes, argv[2]);
    else if (std::string(argv[3]) == "full-directory-rename") full_directory_rename(bytes, argv[2]);
    else crash_prefixes(bytes, unsigned(std::stoul(argv[3])), argv[2]);
    return 0;
}
