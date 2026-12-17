// SPDX-License-Identifier: Apache-2.0
// Host-only fault model for original allocation/resize transactions.
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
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
    std::vector<uint8_t> current, durable;
    int calls = 0, cut = -1;
    unsigned writes = 0;
    bool through = false, persist_failure = false;
    uint64_t short_offset = ~uint64_t(0);
    size_t short_bytes = 0;
    bool short_written = false;
    uint64_t read_limit = ~uint64_t(0);
};

static bool read_device(void *context, uint64_t offset, void *output, xjext4::Size bytes)
{
    auto &device = *static_cast<Device *>(context);
    assert(offset <= device.current.size() && bytes <= device.current.size() - offset);
    if (offset + bytes > device.read_limit) return false;
    std::memcpy(output, device.current.data() + offset, bytes);
    return true;
}

static bool write_device(void *context, uint64_t offset, const void *input, xjext4::Size bytes)
{
    auto &device = *static_cast<Device *>(context);
    assert(offset <= device.current.size() && bytes <= device.current.size() - offset);
    ++device.writes;
    bool failed = device.calls++ == device.cut;
    if (failed && !device.persist_failure) return false;
    // The target block may be in the middle of a gathered checkpoint.
    if (!device.short_written && offset <= device.short_offset && device.short_offset - offset < bytes)
    {
        size_t prefix = device.short_offset - offset + device.short_bytes;
        assert(prefix < bytes);
        std::memcpy(device.current.data() + offset, input, prefix);
        std::memcpy(device.durable.data() + offset, input, prefix);
        device.short_written = true;
        return false;
    }
    std::memcpy(device.current.data() + offset, input, bytes);
    if (device.through || failed) std::memcpy(device.durable.data() + offset, input, bytes);
    return !failed;
}

static bool flush_device(void *context)
{
    auto &device = *static_cast<Device *>(context);
    bool failed = device.calls++ == device.cut;
    if (!failed || device.persist_failure) device.durable = device.current;
    return !failed;
}

static xjext4::WriteDevice interface(Device &device)
{
    return {read_device, write_device, flush_device, &device, device.current.size(), nullptr};
}

static xjext4::Inode target(const xjext4::Volume &volume)
{
    xjext4::Inode root, file;
    assert(volume.read_inode(2, root) == 0);
    assert(volume.lookup(root, "target", file) == 0);
    return file;
}

static std::vector<uint8_t> contents(const xjext4::Volume &volume, uint32_t number)
{
    xjext4::Inode file;
    assert(volume.read_inode(number, file) == 0);
    std::vector<uint8_t> bytes(file.size);
    if (bytes.empty()) return bytes;
    size_t completed;
    assert(volume.read(file, 0, bytes.data(), bytes.size(), completed) == 0 && completed == bytes.size());
    return bytes;
}

static void save_check(const char *path, const std::vector<uint8_t> &bytes)
{
    {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        assert(output.good());
    }
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid)
    {
        int sink = open("/dev/null", O_WRONLY);
        assert(sink >= 0 && dup2(sink, STDOUT_FILENO) >= 0 && dup2(sink, STDERR_FILENO) >= 0);
        execlp("e2fsck", "e2fsck", "-fn", path, static_cast<char *>(nullptr));
        _exit(127);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        std::cerr << "fsck failed for " << path << " status=" << status << '\n';
    assert(WIFEXITED(status) && !WEXITSTATUS(status));
}

static uint16_t le16(const uint8_t *p) { return uint16_t(p[0]) | uint16_t(p[1]) << 8; }
static uint32_t le32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    std::string mode(argv[1]), operation(argv[2]);
    Device device;
    std::ifstream input(argv[3], std::ios::binary);
    device.current.assign(std::istreambuf_iterator<char>(input), {});
    device.durable = device.current;
    const auto original = device.current;
    auto workspace = std::make_unique<xjext4::WriteWorkspace>();
    xjext4::Volume ro{};
    assert(ro.mount(read_device, &device, device.current.size()) == 0);
    auto inode = target(ro);
    auto old = contents(ro, inode.number);
    const uint32_t size = ro.block_size();
    const uint64_t timestamp = 1740000000;
    const uint64_t offset = old.size() + 2 * size + 17;
    std::vector<uint8_t> payload(777, 0xa7);
    auto expected = old;
    if (operation == "grow")
    {
        expected.resize(offset + payload.size());
        std::copy(payload.begin(), payload.end(), expected.begin() + offset);
    }
    else if (operation == "shrink") expected.resize(777);
    else assert(false);
    auto mutate = [&](xjext4::WriteSession &session) -> int
    {
        if (operation == "shrink") return session.truncate(inode.number, 777, timestamp);
        size_t completed;
        int error = session.pwrite(inode.number, offset, payload.data(), payload.size(), timestamp, completed);
        if (!error) assert(completed == payload.size());
        return error;
    };
    int total_calls;
    {
        auto session = std::make_unique<xjext4::WriteSession>();
        assert(session->open(interface(device), *workspace) == 0);
        if (mode == "bad-bitmap")
        {
            // The bitmap and descriptor checksums are valid. A count or
            // padding mismatch in the after-state must stop before journaling.
            const unsigned before = device.writes;
            assert(mutate(*session) < 0 && session->failed() && device.writes == before);
            return 0;
        }
        if (mode == "allocate")
        {
            xjext4::Inode file{};
            assert(session->create(2, "fresh", 0100600, 0, 0, timestamp, file) == 0);
            const size_t free_blocks = le32(device.current.data() + 1024 + 0xc);
            assert(free_blocks && free_blocks <= device.current.size() / size);
            session->enable_large_writes();
            std::vector<uint8_t> data((free_blocks + 2) * size);
            for (size_t i = 0; i < free_blocks; ++i) std::fill_n(data.data() + i * size, size, uint8_t(i + 1));
            // The fixture leaves only a contiguous free tail. No earlier data
            // from these blocks is needed to validate their new contents.
            device.read_limit = device.current.size() - free_blocks * size;
            size_t completed = 0;
            // Only 62 blocks fit. After the first 48, retry in ordinary
            // eight-block chunks and report just the committed prefix.
            assert(session->pwrite(file.number, 0, data.data(), data.size(), timestamp, completed) == -ENOSPC);
            assert(completed == free_blocks / 8 * 8 * size && !session->failed());
            size_t remaining = free_blocks * size - completed;
            size_t tail = 0;
            assert(session->pwrite(file.number, completed, data.data() + completed, remaining, timestamp, tail) == 0);
            assert(tail == remaining);
            device.read_limit = device.current.size();
            unsigned before = device.writes;
            assert(session->pwrite(file.number, free_blocks * size, data.data(), 1, timestamp, completed) == -ENOSPC);
            assert(!completed && device.writes == before && !session->failed());
            assert(session->close() == 0);
            save_check(argv[4], device.durable);
            return 0;
        }
        if (mode == "enospc")
        {
            unsigned before = device.writes;
            auto baseline = device.current;
            size_t completed = 77;
            assert(session->pwrite(inode.number, offset, payload.data(), payload.size(), timestamp, completed) == -ENOSPC);
            assert(!completed && device.writes == before && device.current == baseline && !session->failed());
            assert(session->close() == 0);
            save_check(argv[4], device.durable);
            std::cout << "ENOSPC rolls back all prepared metadata with zero device writes\n";
            return 0;
        }
        assert(mutate(*session) == 0);
        assert(contents(session->view(), inode.number) == expected);
        assert(session->close() == 0);
        total_calls = device.calls;
    }
    if (mode == "normal")
    {
        save_check(argv[4], device.durable);
        // Re-expansion is sparse and cannot expose the bytes freed by shrink.
        if (operation == "shrink")
        {
            auto session = std::make_unique<xjext4::WriteSession>();
            assert(session->open(interface(device), *workspace) == 0);
            assert(session->truncate(inode.number, old.size() + 3 * size, timestamp + 1) == 0);
            expected.resize(old.size() + 3 * size);
            assert(contents(session->view(), inode.number) == expected);
            std::vector<uint8_t> large(20 * size + 59, 0x5d);
            size_t completed;
            assert(session->pwrite(inode.number, 0, large.data(), large.size(), timestamp + 2, completed) == 0);
            assert(completed == large.size() && contents(session->view(), inode.number) == large);
            assert(session->truncate(inode.number, 0, timestamp + 3) == 0);
            assert(contents(session->view(), inode.number).empty());
            assert(session->close() == 0);
            save_check(argv[4], device.durable);
        }
        std::cout << "growth holes, zero tails, counts and truncate persistence passed\n";
        return 0;
    }
    if (mode == "cuts")
    {
        for (bool through : {false, true}) for (bool persist : {false, true})
            for (int cut = 0; cut < total_calls; ++cut)
            {
                device.current = device.durable = original;
                device.calls = device.writes = 0;
                device.cut = cut;
                device.through = through;
                device.persist_failure = persist;
                auto session = std::make_unique<xjext4::WriteSession>();
                int error = session->open(interface(device), *workspace);
                if (!error) error = mutate(*session);
                if (!error) error = session->close();
                assert(error < 0);
                if (session->failed())
                {
                    int before = device.calls;
                    assert(mutate(*session) < 0 && session->close() < 0 && before == device.calls);
                }
                device.current = device.durable;
                device.cut = -1;
                auto recovery = std::make_unique<xjext4::WriteSession>();
                int recovered = recovery->open(interface(device), *workspace);
                if (recovered) std::cerr << "recover error=" << recovered << " cut=" << cut
                                         << " through=" << through << " persist=" << persist << '\n';
                assert(!recovered);
                auto result = contents(recovery->view(), inode.number);
                assert(result == old || result == expected);
                assert(recovery->close() == 0);
                save_check(argv[4], device.durable);
            }
        std::cout << "every write/flush boundary and four persistence models passed fsck\n";
        return 0;
    }
    if (mode == "torn")
    {
        const auto *super = original.data() + 1024;
        uint64_t gdt = uint64_t(le32(super + 0x14) + 1) * size;
        uint16_t descriptor_size = (le32(super + 0x60) & 0x80U) ? le16(super + 0xfe) : 32;
        uint64_t inode_table = le32(original.data() + gdt + 8);
        if (descriptor_size >= 64) inode_table |= uint64_t(le32(original.data() + gdt + 0x28)) << 32;
        uint64_t inode_address = inode_table * size + uint64_t(inode.number - 1) * le16(super + 0x58);
        for (unsigned which = 0; which < 3; ++which)
        {
            device.current = device.durable = original;
            device.calls = device.writes = 0;
            device.cut = -1;
            device.through = true;
            device.short_offset = ~uint64_t(0);
            device.short_written = false;
            auto session = std::make_unique<xjext4::WriteSession>();
            assert(session->open(interface(device), *workspace) == 0);
            device.short_offset = which == 0 ? uint64_t(1024 / size) * size :
                                  which == 1 ? gdt : inode_address / size * size;
            device.short_bytes = which == 0 ? 1024 % size + 0x14 :
                                 which == 1 ? 0xe : inode_address % size + 0x14;
            assert(mutate(*session) == -EIO && device.short_written && session->failed());
            device.current = device.durable;
            device.short_offset = ~uint64_t(0);
            auto recovery = std::make_unique<xjext4::WriteSession>();
            int recovered = recovery->open(interface(device), *workspace);
            if (recovered) std::cerr << "torn recover error=" << recovered << " kind=" << which << '\n';
            assert(!recovered);
            assert(contents(recovery->view(), inode.number) == expected);
            assert(recovery->close() == 0);
            save_check(argv[4], device.durable);
        }
        std::cout << "torn super/GDT/inode checkpoints recovered from committed journal\n";
        return 0;
    }
    return 64;
}
