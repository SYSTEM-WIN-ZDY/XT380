// SPDX-License-Identifier: Apache-2.0
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <installer/partition_table.h>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace xjinstaller::partition;
struct Disk
{
    uint64_t                                     bytes = 512 * MiB;
    std::map<uint64_t, std::array<uint8_t, 512>> sectors;
    unsigned                                     requests = 0, fail = 0, after_failure = 0, writes = 0;
    bool                                         failed = false;
    bool                                         request()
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
    static bool read(void *opaque, uint64_t offset, void *data, size_t count)
    {
        auto &d = *static_cast<Disk *>(opaque);
        if (!d.request()) return false;
        assert(offset % 512 == 0 && count % 512 == 0 && offset <= d.bytes && count <= d.bytes - offset);
        auto *p = static_cast<uint8_t *>(data);
        while (count)
        {
            auto i = d.sectors.find(offset / 512);
            if (i == d.sectors.end())
                std::memset(p, 0, 512);
            else
                std::memcpy(p, i->second.data(), 512);
            offset += 512;
            p      += 512;
            count  -= 512;
        }
        return true;
    }
    static bool write(void *opaque, uint64_t offset, const void *data, size_t count)
    {
        auto &d = *static_cast<Disk *>(opaque);
        if (!d.request()) return false;
        assert(offset % 512 == 0 && count % 512 == 0 && offset <= d.bytes && count <= d.bytes - offset);
        // Every editor write must stay outside ALL partition data regions.
        assert(offset + count <= MiB || offset >= d.bytes - MiB);
        ++d.writes;
        auto *p = static_cast<const uint8_t *>(data);
        while (count)
        {
            std::memcpy(d.sectors[offset / 512].data(), p, 512);
            offset += 512;
            p      += 512;
            count  -= 512;
        }
        return true;
    }
    static bool flush(void *opaque)
    {
        return static_cast<Disk *>(opaque)->request();
    }
    Device device()
    {
        return {this, bytes, read, write, flush};
    }
    void reset()
    {
        requests = after_failure = writes = fail = 0;
        failed                                   = false;
    }
};

static void set32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = uint8_t(value >> (i * 8));
}

static void seal_header(Disk &disk, uint64_t lba)
{
    auto &header = disk.sectors[lba];
    set32(header.data() + 16, 0);
    set32(header.data() + 16, crc32(header.data(), 92));
}

static void seal_arrays(Disk &disk)
{
    std::array<uint8_t, 16384> entries{};
    for (unsigned i = 0; i < 32; ++i)
    {
        std::memcpy(entries.data() + i * 512, disk.sectors[2 + i].data(), 512);
        disk.sectors[disk.bytes / 512 - 33 + i] = disk.sectors[2 + i];
    }
    for (uint64_t lba : std::array<uint64_t, 2>{1, disk.bytes / 512 - 1})
    {
        set32(disk.sectors[lba].data() + 88, crc32(entries.data(), entries.size()));
        seal_header(disk, lba);
    }
}

static void pmbr_compatibility_and_diagnostics()
{
    Disk disk;
    disk.bytes = 500118192ULL * 512;
    auto before = std::make_unique<Table>(), after = std::make_unique<Table>(), scratch = std::make_unique<Table>();
    uint8_t disk_guid[16] = {1}, root_guid[16] = {2}, foreign_guid[16] = {3}, new_guid[16] = {4};
    assert(crc32("123456789", 9) == 0xcbf43926U);
    assert(load(disk.device(), *before) == 0 && before->scheme == Scheme::Empty);
    assert(initialize(disk.bytes, disk_guid, *after) == 0);
    unsigned number = 0;
    assert(create(*after, Alignment, 300 * Alignment, root_guid, Filesystem::Ext4, false, number) == 0);
    assert(create(*after, 320 * Alignment, 160 * Alignment, foreign_guid, Filesystem::Ntfs, false, number) == 0);
    assert(commit(disk.device(), *before, *after, *scratch) == 0);

    LoadDiagnostic diagnostic{};
    disk.reset();
    assert(load(disk.device(), *before, &diagnostic) == 0 && !diagnostic.reason && !diagnostic.pmbr_size_saturated);
    assert(!disk.writes);
    Disk saturated = disk;
    set32(saturated.sectors[0].data() + 458, 0xffffffffU);
    saturated.reset();
    assert(load(saturated.device(), *before, &diagnostic) == 0 && diagnostic.pmbr_size_saturated && !diagnostic.reason);
    assert(before->scheme == Scheme::Gpt && before->count == 128 && !saturated.writes);
    unsigned load_requests = saturated.requests;

    auto refused = [&](Disk candidate, int error, const char *reason, uint64_t lba, unsigned slot = 0) {
        candidate.reset();
        LoadDiagnostic evidence{};
        assert(load(candidate.device(), *scratch, &evidence) == error);
        assert(evidence.reason && std::strcmp(evidence.reason, reason) == 0);
        assert(evidence.lba == lba && evidence.slot == slot && !candidate.writes && !candidate.after_failure);
        return evidence;
    };
    Disk bad = saturated;
    set32(bad.sectors[0].data() + 458, uint32_t(disk.bytes / 512 - 2));
    auto evidence = refused(bad, -22, "protective-mbr-size", 0, 1);
    assert(evidence.actual == disk.bytes / 512 - 2 && evidence.expected == disk.bytes / 512 - 1);
    bad = saturated;
    set32(bad.sectors[0].data() + 454, 2);
    refused(bad, -22, "protective-mbr-start", 0, 1);
    bad = saturated;
    bad.sectors[0][510] ^= 1;
    refused(bad, -22, "protective-mbr-signature", 0);
    bad = saturated;
    bad.sectors[0][450] = 7;
    refused(bad, -95, "hybrid-mbr", 0, 1);
    bad = saturated;
    std::memcpy(bad.sectors[0].data() + 462, bad.sectors[0].data() + 446, 16);
    refused(bad, -22, "protective-mbr-count", 0);
    bad = saturated;
    bad.sectors[1][16] ^= 1;
    refused(bad, -22, "primary-header-crc", 1);
    bad = saturated;
    bad.sectors[disk.bytes / 512 - 1][16] ^= 1;
    evidence = refused(bad, -22, "backup-header-crc", disk.bytes / 512 - 1);
    assert(evidence.actual != evidence.expected);
    bad = saturated;
    bad.sectors[disk.bytes / 512 - 1] = {};
    refused(bad, -22, "backup-header-signature", disk.bytes / 512 - 1);
    bad = saturated;
    bad.sectors[disk.bytes / 512 - 33][0] ^= 1;
    refused(bad, -22, "backup-array-mismatch", disk.bytes / 512 - 33);
    bad = saturated;
    bad.sectors[2][0] ^= 1;
    bad.sectors[disk.bytes / 512 - 33][0] ^= 1;
    refused(bad, -22, "partition-array-crc", 2);
    bad = saturated;
    bad.sectors[disk.bytes / 512 - 1][56] ^= 0x80;
    seal_header(bad, disk.bytes / 512 - 1);
    refused(bad, -22, "gpt-disk-guid-mismatch", disk.bytes / 512 - 1);
    bad = saturated;
    set32(bad.sectors[disk.bytes / 512 - 1].data() + 40, 35);
    seal_header(bad, disk.bytes / 512 - 1);
    refused(bad, -22, "gpt-first-usable-mismatch", disk.bytes / 512 - 1);
    bad = saturated;
    set32(bad.sectors[disk.bytes / 512 - 1].data() + 80, 127);
    seal_header(bad, disk.bytes / 512 - 1);
    refused(bad, -22, "gpt-entry-count-mismatch", disk.bytes / 512 - 1);
    bad = saturated;
    set32(bad.sectors[2].data() + 128 + 32, Alignment);
    seal_arrays(bad);
    refused(bad, -22, "partition-overlap", 2, 2);
    bad = saturated;
    std::memcpy(bad.sectors[2].data() + 128 + 16, bad.sectors[2].data() + 16, 16);
    seal_arrays(bad);
    refused(bad, -22, "partition-guid-duplicate", 2, 2);
    bad = saturated;
    set32(bad.sectors[2].data() + 32, 1);
    seal_arrays(bad);
    refused(bad, -22, "partition-range", 2, 1);

    for (unsigned fail = 1; fail <= load_requests; ++fail)
    {
        Disk fault = saturated;
        fault.reset();
        fault.fail = fail;
        assert(load(fault.device(), *scratch, &diagnostic) == -5 && diagnostic.reason);
        assert(fault.failed && !fault.after_failure && !fault.writes);
    }

    // Editing a compatible disk retains the exact protective MBR bytes and
    // foreign entry. The ordinary backup-first/flush/readback commit still runs.
    saturated.reset();
    assert(load(saturated.device(), *before) == 0);
    *after = *before;
    assert(create(*after, 600 * Alignment, 100 * Alignment, new_guid, Filesystem::Ext4, false, number) == 0);
    auto mbr = saturated.sectors[0];
    assert(commit(saturated.device(), *before, *after, *scratch) == 0 && saturated.writes);
    assert(saturated.sectors[0] == mbr && std::memcmp(before->entries + 128, scratch->entries + 128, 128) == 0);
    assert(load(disk.device(), *scratch, &diagnostic) == 0 && !diagnostic.reason && !diagnostic.pmbr_size_saturated);

    Disk large;
    large.bytes = 4ULL * 1024 * 1024 * MiB;
    assert(load(large.device(), *before) == 0);
    assert(initialize(large.bytes, disk_guid, *after) == 0);
    assert(commit(large.device(), *before, *after, *scratch) == 0);
    assert(load(large.device(), *scratch, &diagnostic) == 0 && !diagnostic.pmbr_size_saturated);
    std::printf("saturated PMBR accepted; strict GPT diagnostics and %u scan I/O failures passed\n", load_requests);
}

int main(int argc, char **argv)
{
    pmbr_compatibility_and_diagnostics();
    auto    before = std::make_unique<Table>(), after = std::make_unique<Table>(), scratch = std::make_unique<Table>();
    uint8_t disk_guid[16] = {1}, root_guid[16] = {2}, esp_guid[16] = {3}, foreign_guid[16] = {4};
    Disk    d;
    assert(load(d.device(), *before) == 0 && before->scheme == Scheme::Empty);
    assert(initialize(d.bytes, disk_guid, *after) == 0);
    unsigned root = 0, foreign = 0, esp = 0;
    assert(create(*after, Alignment, 300 * Alignment, root_guid, Filesystem::Ext4, false, root) == 0 && root == 1);
    assert(create(*after, 320 * Alignment, 160 * Alignment, foreign_guid, Filesystem::Ntfs, false, foreign) == 0);
    auto foreign_entry = std::array<uint8_t, 128>{};
    std::memcpy(foreign_entry.data(), after->entries + 128, 128);
    assert(commit(d.device(), *before, *after, *scratch) == 0);
    assert(load(d.device(), *before) == 0 && same(*before, *after));
    *after = *before;
    assert(split_for_install(*after, root, esp_guid, esp) == 0 && esp == 3);
    Entry e;
    assert(entry(*after, esp, e) == 0 && e.esp && (e.last - e.first + 1) * 512 == DefaultEspBytes);
    assert(entry(*after, root, e) == 0 && e.first == 101 * Alignment);
    assert(std::memcmp(foreign_entry.data(), after->entries + 128, 128) == 0);
    Disk original = d;
    d.reset();
    assert(commit(d.device(), *before, *after, *scratch) == 0);
    unsigned total = d.requests;
    assert(total > 10 && !d.after_failure);
    // Fail every backend request, including both flushes and both GPT copies.
    for (unsigned fail = 1; fail <= total; ++fail)
    {
        Disk fault = original;
        fault.reset();
        fault.fail = fail;
        assert(commit(fault.device(), *before, *after, *scratch) != 0);
        assert(fault.failed && !fault.after_failure);
        auto i = fault.sectors.find(320 * Alignment);
        assert(i == fault.sectors.end());
    }
    Disk stale           = original;
    stale.sectors[0][1] ^= 0x80;
    stale.reset();
    assert(commit(stale.device(), *before, *after, *scratch) == -116 && !stale.writes);
    assert(load(d.device(), *before) == 0);
    *after     = *before;
    auto saved = *after;
    assert(create(*after, 320 * Alignment, Alignment, disk_guid, Filesystem::Ext4, false, root) != 0);
    assert(same(saved, *after));
    assert(set_filesystem(*after, esp, Filesystem::Ntfs) != 0 && same(saved, *after));
    assert(erase(*after, 2) == 0);
    assert(free_range(*after, 320 * Alignment, 480 * Alignment - 1));
    assert(commit(d.device(), *before, *after, *scratch) == 0);
    // A damaged backup CRC must refuse all mutation before its first write.
    Disk corrupt                            = d;
    corrupt.sectors[d.bytes / 512 - 1][16] ^= 1;
    corrupt.reset();
    assert(load(corrupt.device(), *scratch) != 0 && !corrupt.writes);
    uint8_t block[4096] = {};
    block[510]          = 0x55;
    block[511]          = 0xaa;
    std::memcpy(block + 3, "EXFAT   ", 8);
    assert(identify(block, sizeof(block)) == Filesystem::ExFat);
    std::memcpy(block + 3, "NTFS    ", 8);
    assert(identify(block, sizeof(block)) == Filesystem::Ntfs);
    std::memset(block, 0, sizeof(block));
    block[1080] = 0x53;
    block[1081] = 0xef;
    assert(identify(block, sizeof(block)) == Filesystem::Ext4);
    if (argc == 2)
    {
        std::ofstream image(argv[1], std::ios::binary);
        image.seekp(d.bytes - 1);
        image.put(0);
        for (const auto &[lba, data] : d.sectors)
        {
            image.seekp(lba * 512);
            image.write(reinterpret_cast<const char *>(data.data()), 512);
        }
    }
    std::printf("partition editor passed: %u injected failures; foreign entries and data preserved\n", total);
}
