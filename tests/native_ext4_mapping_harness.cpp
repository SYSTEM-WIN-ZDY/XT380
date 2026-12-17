// SPDX-License-Identifier: Apache-2.0
// Original host-side tests of extent/indirect mapping and durable I/O prefixes.
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

struct Device
{
    std::vector<uint8_t> current, durable, orphan_snapshot;
    int calls = 0, cut = -1;
    bool through = false, persist_failure = false;
    bool saw_orphan = false;
    unsigned torn_phase = 0;
    bool torn_fired = false;
    uint64_t torn_inode_high = 0;
};

static bool read_device(void *context, uint64_t offset, void *output, xjext4::Size length)
{
    auto &device = *static_cast<Device *>(context);
    assert(offset <= device.current.size() && length <= device.current.size() - offset);
    std::memcpy(output, device.current.data() + offset, length);
    return true;
}

static bool write_device(void *context, uint64_t offset, const void *input, xjext4::Size length)
{
    auto &device = *static_cast<Device *>(context);
    assert(offset <= device.current.size() && length <= device.current.size() - offset);
    bool failed = device.calls++ == device.cut;
    if (failed && !device.persist_failure) return false;
    constexpr uint64_t orphan_offset = 1024 + 0xe8;
    if (offset <= orphan_offset && orphan_offset + 4 - offset <= length)
    {
        const auto *head = static_cast<const uint8_t *>(input) + orphan_offset - offset;
        device.saw_orphan |= head[0] || head[1] || head[2] || head[3];
        bool nonzero = head[0] || head[1] || head[2] || head[3];
        if (!device.torn_fired && ((device.torn_phase == 1 && nonzero) ||
                                  (device.torn_phase == 2 && !nonzero && device.saw_orphan)))
        {
            size_t prefix = size_t(orphan_offset - offset + 1);
            std::memcpy(device.current.data() + offset, input, prefix);
            std::memcpy(device.durable.data() + offset, input, prefix);
            device.torn_fired = true;
            return false;
        }
    }
    if (device.torn_phase == 3 && !device.torn_fired && offset <= device.torn_inode_high &&
        device.torn_inode_high + 4 - offset <= length)
    {
        size_t suffix = size_t(device.torn_inode_high - offset);
        const auto *bytes = static_cast<const uint8_t *>(input);
        std::memcpy(device.current.data() + offset + suffix, bytes + suffix, length - suffix);
        std::memcpy(device.durable.data() + offset + suffix, bytes + suffix, length - suffix);
        device.torn_fired = true;
        return false;
    }
    std::memcpy(device.current.data() + offset, input, length);
    if (device.through || failed) std::memcpy(device.durable.data() + offset, input, length);
    return !failed;
}

static bool flush_device(void *context)
{
    auto &device = *static_cast<Device *>(context);
    bool failed = device.calls++ == device.cut;
    if (!failed || device.persist_failure) device.durable = device.current;
    if ((!failed || device.persist_failure) && device.orphan_snapshot.empty())
    {
        const auto *head = device.durable.data() + 1024 + 0xe8;
        if (head[0] || head[1] || head[2] || head[3]) device.orphan_snapshot = device.durable;
    }
    return !failed;
}

static xjext4::WriteDevice interface(Device &device)
{
    return {read_device, write_device, flush_device, &device, device.current.size(), nullptr};
}

static xjext4::Inode target(const xjext4::Volume &volume)
{
    xjext4::Inode root, inode;
    assert(volume.read_inode(2, root) == 0);
    assert(volume.lookup(root, "target", inode) == 0);
    return inode;
}

static uint16_t le16(const uint8_t *p) { return uint16_t(p[0]) | uint16_t(p[1]) << 8; }
static uint32_t le32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

static void save(const char *path, const std::vector<uint8_t> &bytes)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    assert(file.good());
}

static void fsck(const char *path)
{
    pid_t child = fork();
    assert(child >= 0);
    if (!child)
    {
        int sink = open("/dev/null", O_WRONLY);
        assert(sink >= 0 && dup2(sink, STDOUT_FILENO) >= 0 && dup2(sink, STDERR_FILENO) >= 0);
        execlp("e2fsck", "e2fsck", "-fn", path, static_cast<char *>(nullptr));
        _exit(127);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && !WEXITSTATUS(status));
}

static int write_point(xjext4::WriteSession &session, uint32_t number, uint64_t logical, uint32_t block)
{
    std::vector<uint8_t> bytes(block, uint8_t(logical * 13 + 97));
    size_t completed = 0;
    int error = session.pwrite(number, logical * block, bytes.data(), bytes.size(), 2200000000ULL, completed);
    if (!error) assert(completed == bytes.size());
    return error;
}

static void check_point(const xjext4::Volume &volume, uint32_t number, uint64_t logical, uint32_t block)
{
    xjext4::Inode inode;
    assert(volume.read_inode(number, inode) == 0);
    std::vector<uint8_t> bytes(block);
    size_t completed = 0;
    assert(volume.read(inode, logical * block, bytes.data(), block, completed) == 0);
    assert(completed == block);
    for (auto byte : bytes) assert(byte == uint8_t(logical * 13 + 97));
}

static void check_truncated(const xjext4::Volume &volume, uint32_t number, uint32_t block)
{
    xjext4::Inode inode;
    assert(volume.read_inode(number, inode) == 0);
    assert(inode.size == 777 && inode.blocks_512 == block / 512);
    std::vector<uint8_t> bytes(777);
    size_t completed;
    assert(volume.read(inode, 0, bytes.data(), bytes.size(), completed) == 0 && completed == bytes.size());
    for (auto byte : bytes) assert(byte == 97);
}

int main(int argc, char **argv)
{
    assert(argc == 6);
    std::string mode = argv[1];
    unsigned count = unsigned(std::stoul(argv[2]));
    Device device;
    std::ifstream input(argv[3], std::ios::binary);
    device.current.assign(std::istreambuf_iterator<char>(input), {});
    device.durable = device.current;
    auto workspace = std::make_unique<xjext4::WriteWorkspace>();
    auto session = std::make_unique<xjext4::WriteSession>();
    if (mode == "recovercuts")
    {
        const auto original = device.current;
        assert(session->open(interface(device), *workspace) == 0);
        int calls = device.calls;
        auto inode = target(session->view());
        uint32_t block = session->view().block_size();
        check_truncated(session->view(), inode.number, block);
        assert(session->close() == 0);
        for (unsigned model = 0; model < 4; ++model)
            for (int cut = 0; cut <= calls; ++cut)
            {
                device = {};
                device.current = device.durable = original;
                device.cut = cut;
                device.through = model & 1U;
                device.persist_failure = model & 2U;
                session = std::make_unique<xjext4::WriteSession>();
                int error = session->open(interface(device), *workspace);
                assert(!error || error == -EIO);
                device.current = device.durable;
                device.cut = -1;
                device.through = device.persist_failure = false;
                session = std::make_unique<xjext4::WriteSession>();
                error = session->open(interface(device), *workspace);
                if (error) std::cerr << "second recovery model=" << model << " cut=" << cut << " error=" << error << '\n';
                assert(error == 0);
                check_truncated(session->view(), inode.number, block);
                // Expansion must observe zeros in the retained block's tail.
                assert(session->truncate(inode.number, block + 37, 2200000001ULL) == 0);
                auto grown = target(session->view());
                std::vector<uint8_t> bytes(block + 37 - 777);
                size_t completed;
                assert(session->view().read(grown, 777, bytes.data(), bytes.size(), completed) == 0);
                assert(completed == bytes.size());
                for (auto byte : bytes) assert(byte == 0);
                assert(session->close() == 0);
                save(argv[4], device.durable);
                fsck(argv[4]);
            }
        std::cout << "every recovery I/O cut and zeroed retained tail passed\n";
        return 0;
    }
    int error = session->open(interface(device), *workspace);
    if (mode == "rejectorphan")
    {
        assert(error == -EUCLEAN || error == -EOPNOTSUPP || error == -ENOENT);
        assert(device.calls == 0);
        std::cout << "invalid orphan rejected before writes or flushes\n";
        return 0;
    }
    if (error) std::cerr << "open=" << error << '\n';
    assert(error == 0);
    auto inode = target(session->view());
    uint32_t block = session->view().block_size();
    if (mode == "extent")
    {
        for (unsigned i = 0; i < count; ++i)
        {
            error = write_point(*session, inode.number, uint64_t(i) * 2, block);
            if (error) std::cerr << "extent point " << i << " error " << error << '\n';
            assert(error == 0);
        }
        for (unsigned i = 0; i < count; ++i) check_point(session->view(), inode.number, uint64_t(i) * 2, block);
        inode = target(session->view());
        std::vector<uint8_t> hole(block);
        for (unsigned i = 0; i + 1 < count; ++i)
        {
            size_t completed;
            assert(session->view().read(inode, (uint64_t(i) * 2 + 1) * block,
                                        hole.data(), hole.size(), completed) == 0 && completed == block);
            for (auto byte : hole) assert(byte == 0);
        }
        unsigned depth = le16(inode.block_map + 6);
        assert(depth == unsigned(std::stoul(argv[5])));
        assert(inode.ctime == 2200000000ULL && inode.mtime == 2200000000ULL);
        assert(session->close() == 0);
        save(argv[4], device.durable);
        std::cout << "extent depth " << depth << " readback passed\n";
        return 0;
    }
    if (mode == "truncate")
    {
        assert(session->truncate(inode.number, 0, 2200000001ULL) == 0);
        inode = target(session->view());
        assert(!inode.size && !inode.blocks_512 && !le16(inode.block_map + 6));
        assert(session->close() == 0);
        save(argv[4], device.durable);
        std::cout << "tree and data release passed\n";
        return 0;
    }
    if (mode == "legacy")
    {
        uint64_t n = block / 4;
        uint64_t logical[] = {0, 11, 12, 12 + n - 1, 12 + n, 12 + n + n * n - 1,
                              12 + n + n * n, 12 + n + n * n + n * n + n + 1};
        for (auto point : logical)
        {
            error = write_point(*session, inode.number, point, block);
            if (error) std::cerr << "legacy point " << point << " error " << error << '\n';
            assert(error == 0);
        }
        for (auto point : logical) check_point(session->view(), inode.number, point, block);
        assert(session->close() == 0);
        save(argv[4], device.durable);
        std::cout << "legacy triple-indirect readback passed\n";
        return 0;
    }
    if (mode == "orphantorn")
    {
        assert(inode.number > 255 && inode.size > 0xffffffffULL);
        const auto original = device.current;
        const uint8_t *super = original.data() + 1024;
        uint32_t group = (inode.number - 1) / le32(super + 0x28);
        uint32_t index = (inode.number - 1) % le32(super + 0x28);
        uint64_t descriptor = uint64_t(le32(super + 0x14) + 1) * block + uint64_t(group) * le16(super + 0xfe);
        uint64_t table = le32(original.data() + descriptor + 8);
        if (le32(super + 0x60) & 0x80U) table |= uint64_t(le32(original.data() + descriptor + 0x28)) << 32;
        uint64_t inode_high = table * block + uint64_t(index) * le16(super + 0x58) + 0x6c;
        for (unsigned phase = 1; phase <= 3; ++phase)
        {
            device = {};
            device.current = device.durable = original;
            session = std::make_unique<xjext4::WriteSession>();
            assert(session->open(interface(device), *workspace) == 0);
            device.torn_phase = phase;
            device.torn_inode_high = inode_high;
            assert(session->truncate(inode.number, 777, 2200000000ULL) == -EIO && device.torn_fired);
            device.current = device.durable;
            device.torn_phase = 0;
            session = std::make_unique<xjext4::WriteSession>();
            error = session->open(interface(device), *workspace);
            if (error) std::cerr << "torn orphan phase=" << phase << " error=" << error << '\n';
            assert(error == 0);
            check_truncated(session->view(), inode.number, block);
            assert(session->close() == 0);
            save(argv[4], device.durable);
            fsck(argv[4]);
        }
        std::cout << "torn orphan-head bytes and split inode-size words recovered\n";
        return 0;
    }
    assert(mode == "cuts" || mode == "orphancuts" || mode == "legacycuts");
    bool orphan = mode == "orphancuts";
    uint64_t new_point = mode == "legacycuts" ? std::stoull(argv[5]) : uint64_t(count) * 2;
    auto mutate = [&]()
    {
        return orphan ? session->truncate(inode.number, 777, 2200000000ULL) :
                        write_point(*session, inode.number, new_point, block);
    };
    // Opening only marks recovery-needed; cut indices below begin at the
    // actual mapping mutation, including each write and durability barrier.
    const auto original = device.current;
    uint64_t old_size = inode.size;
    device.calls = 0;
    error = mutate();
    if (error) std::cerr << "reference mutation error=" << error << '\n';
    assert(error == 0);
    if (orphan) assert(device.saw_orphan);
    int calls = device.calls;
    if (orphan)
    {
        assert(!device.orphan_snapshot.empty());
        std::string pending = std::string(argv[4]) + ".linux-pending";
        save(pending.c_str(), device.orphan_snapshot);
    }
    assert(session->close() == 0);
    save(argv[4], device.durable);
    for (unsigned model = 0; model < 4; ++model)
        for (int cut = 0; cut <= calls; ++cut)
        {
            device = {};
            device.current = original;
            device.durable = original;
            session = std::make_unique<xjext4::WriteSession>();
            assert(session->open(interface(device), *workspace) == 0);
            device.calls = 0;
            device.cut = cut;
            device.through = model & 1U;
            device.persist_failure = model & 2U;
            error = mutate();
            assert(!error || error == -EIO);
            device.current = device.durable;
            device.cut = -1;
            device.through = false;
            device.persist_failure = false;
            xjext4::Volume strict;
            assert(strict.mount(read_device, &device, device.current.size()) != 0);
            session = std::make_unique<xjext4::WriteSession>();
            error = session->open(interface(device), *workspace);
            if (error) std::cerr << "recovery model=" << model << " cut=" << cut << " error=" << error << '\n';
            assert(error == 0);
            auto recovered = target(session->view());
            uint64_t new_size = orphan ? 777 : (new_point + 1) * block;
            assert(recovered.size == old_size || recovered.size == new_size);
            if (!orphan || recovered.size == old_size)
                for (unsigned i = 0; i < count; ++i)
                    check_point(session->view(), inode.number, uint64_t(i) * 2, block);
            if (recovered.size == new_size)
            {
                if (!orphan) check_point(session->view(), inode.number, new_point, block);
                else
                {
                    std::vector<uint8_t> bytes(777);
                    size_t completed;
                    assert(session->view().read(recovered, 0, bytes.data(), bytes.size(), completed) == 0);
                    assert(completed == bytes.size());
                    for (auto byte : bytes) assert(byte == 97);
                    assert(recovered.blocks_512 == block / 512);
                }
            }
            assert(session->close() == 0);
            save(argv[4], device.durable);
            fsck(argv[4]);
        }
    std::cout << "four persistence models and every mapping I/O cut passed\n";
}
