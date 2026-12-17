// SPDX-License-Identifier: Apache-2.0
#include <installer/disk_layout.h>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace xjinstaller;

static DiskLayoutOptions options(uint64_t disk, uint64_t esp)
{
    DiskLayoutOptions result;
    result.disk_bytes = disk;
    result.esp_bytes = esp;
    for (unsigned i = 0; i < 16; ++i)
    {
        result.identities.disk[i] = uint8_t(i + 1);
        result.identities.root[i] = uint8_t(i + 33);
        result.identities.esp[i] = uint8_t(i + 65);
    }
    return result;
}

static DiskLayoutReadback readback(const DiskLayoutWorkspace &work, const std::vector<uint8_t> &backup)
{
    return {{work.mbr, sizeof(work.mbr)}, {work.primary_header, sizeof(work.primary_header)},
            {work.entries, sizeof(work.entries)}, {work.backup_header, sizeof(work.backup_header)},
            {backup.data(), backup.size()}};
}

static void preflight_tests()
{
    DiskLayoutOptions valid = options(512 * DiskMiB, 64 * DiskMiB);
    std::vector<DiskLayoutOptions> cases;
    for (uint64_t value : {uint64_t(0), 97 * DiskMiB, 512 * DiskMiB + 1, 512 * DiskMiB + 512, uint64_t(-1)})
    {
        auto bad = valid;
        bad.disk_bytes = value;
        cases.push_back(bad);
    }
    for (uint64_t value : {uint64_t(0), 63 * DiskMiB, 64 * DiskMiB + 512, 479 * DiskMiB,
                           uint64_t(-1), uint64_t(1) << 63})
    {
        auto bad = valid;
        bad.esp_bytes = value;
        cases.push_back(bad);
    }
    for (unsigned which = 0; which < 6; ++which)
    {
        auto bad = valid;
        if (which == 0) std::memset(bad.identities.disk, 0, 16);
        if (which == 1) std::memset(bad.identities.root, 0, 16);
        if (which == 2) std::memset(bad.identities.esp, 0, 16);
        if (which == 3) std::memcpy(bad.identities.root, bad.identities.esp, 16);
        if (which == 4) std::memcpy(bad.identities.root, bad.identities.disk, 16);
        if (which == 5) std::memcpy(bad.identities.esp, bad.identities.disk, 16);
        cases.push_back(bad);
    }
    DiskLayout untouched;
    std::memset(&untouched, 0xa5, sizeof(untouched));
    DiskLayout original = untouched;
    for (const auto &bad : cases)
    {
        assert(disk_layout_plan(bad, untouched) == -22);
        assert(std::memcmp(&untouched, &original, sizeof(untouched)) == 0);
    }
    DiskLayout layout;
    assert(disk_layout_plan(valid, layout) == 0);
    auto work = std::make_unique<DiskLayoutWorkspace>();
    std::memset(work.get(), 0x39, sizeof(*work));
    std::vector<uint8_t> saved(reinterpret_cast<uint8_t *>(work.get()),
                               reinterpret_cast<uint8_t *>(work.get()) + sizeof(*work));
    for (unsigned index = 0; index < 10; ++index)
    {
        DiskLayout bad = layout;
        uint64_t *fields[] = {&bad.disk_bytes, &bad.total_sectors, &bad.primary_entries_lba, &bad.backup_entries_lba,
                              &bad.first_usable_lba, &bad.last_usable_lba, &bad.root_first_lba, &bad.root_last_lba,
                              &bad.esp_first_lba, &bad.esp_last_lba};
        ++*fields[index];
        assert(disk_layout_build(bad, *work) == -22);
        assert(std::memcmp(work.get(), saved.data(), sizeof(*work)) == 0);
    }
    assert(disk_layout_build(layout, *work) == 0);
    std::vector<uint8_t> backup(work->entries, work->entries + sizeof(work->entries));
    DiskLayoutReadback good = readback(*work, backup);
    assert(disk_layout_validate(layout, good) == 0);
    unsigned refused = 0;
    for (unsigned index = 0; index < 5; ++index)
    {
        for (unsigned kind = 0; kind < 4; ++kind)
        {
            auto bad = good;
            DiskLayoutSpan *spans[] = {&bad.mbr, &bad.primary_header, &bad.primary_entries,
                                       &bad.backup_header, &bad.backup_entries};
            if (kind == 0) spans[index]->data = nullptr;
            if (kind == 1) --spans[index]->size;
            if (kind == 2) ++spans[index]->size;
            if (kind == 3) spans[index]->data = reinterpret_cast<const uint8_t *>(uintptr_t(-1) - 7);
            assert(disk_layout_validate(layout, bad) == -22);
            ++refused;
        }
    }
    auto alias = good;
    alias.backup_entries = good.primary_entries;
    assert(disk_layout_validate(layout, alias) == -22);
    alias = good;
    alias.backup_header = good.primary_header;
    assert(disk_layout_validate(layout, alias) == -22);
    alias = good;
    alias.primary_header.data = work->mbr + 1;
    assert(disk_layout_validate(layout, alias) == -22);
    std::printf("pure refusals: options=%zu plans=10 spans=%u aliases=3; no workspace mutation\n",
                cases.size(), refused);
}

int main(int argc, char **argv)
{
    if (argc == 2 && std::string(argv[1]) == "preflight")
    {
        preflight_tests();
        return 0;
    }
    assert(argc >= 5);
    DiskLayoutOptions choice = options(std::strtoull(argv[3], nullptr, 0), std::strtoull(argv[4], nullptr, 0));
    DiskLayout layout;
    assert(disk_layout_plan(choice, layout) == 0);
    auto work = std::make_unique<DiskLayoutWorkspace>();
    assert(disk_layout_build(layout, *work) == 0);
    if (std::string(argv[1]) == "emit")
    {
        FILE *output = std::fopen(argv[2], "wb");
        assert(output && std::fwrite(work.get(), 1, sizeof(*work), output) == sizeof(*work));
        assert(std::fclose(output) == 0);
        std::printf("%llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                    static_cast<unsigned long long>(layout.disk_bytes),
                    static_cast<unsigned long long>(layout.total_sectors),
                    static_cast<unsigned long long>(layout.primary_entries_lba),
                    static_cast<unsigned long long>(layout.backup_entries_lba),
                    static_cast<unsigned long long>(layout.first_usable_lba),
                    static_cast<unsigned long long>(layout.last_usable_lba),
                    static_cast<unsigned long long>(layout.root_first_lba),
                    static_cast<unsigned long long>(layout.root_last_lba),
                    static_cast<unsigned long long>(layout.esp_first_lba),
                    static_cast<unsigned long long>(layout.esp_last_lba));
        return 0;
    }
    assert(std::string(argv[1]) == "validate" && argc == 6);
    bool expected = std::strtoul(argv[5], nullptr, 0) != 0;
    int file = open(argv[2], O_RDONLY);
    struct stat status;
    assert(file >= 0 && !fstat(file, &status) && uint64_t(status.st_size) == choice.disk_bytes);
    auto load = [&](void *bytes, size_t size, uint64_t sector)
    {
        assert(pread(file, bytes, size, off_t(sector * 512)) == ssize_t(size));
    };
    // Fixed positions derive exclusively from the immutable plan/device size.
    load(work->mbr, sizeof(work->mbr), 0);
    load(work->primary_header, sizeof(work->primary_header), 1);
    load(work->entries, sizeof(work->entries), layout.primary_entries_lba);
    load(work->backup_header, sizeof(work->backup_header), layout.total_sectors - 1);
    std::vector<uint8_t> backup(DiskTableBytes);
    load(backup.data(), backup.size(), layout.backup_entries_lba);
    assert(close(file) == 0);
    auto view = readback(*work, backup);
    std::vector<uint8_t> saved(reinterpret_cast<uint8_t *>(work.get()),
                               reinterpret_cast<uint8_t *>(work.get()) + sizeof(*work));
    auto saved_backup = backup;
    int result = disk_layout_validate(layout, view);
    assert((result == 0) == expected);
    assert(std::memcmp(work.get(), saved.data(), sizeof(*work)) == 0 && saved_backup == backup);
    std::printf("readback=%d expected=%d immutable=true\n", result, int(expected));
    return 0;
}
