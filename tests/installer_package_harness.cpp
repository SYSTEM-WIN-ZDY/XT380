// SPDX-License-Identifier: Apache-2.0
#include <installer/package.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

int main(int argc, char **argv)
{
    assert(argc >= 3);
    std::ifstream input(argv[1], std::ios::binary);
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
    std::vector<xjpak2::Record> records(4096);
    xjpak2::Limits limits;
    limits.max_bytes = 2 << 20;
    limits.max_entries = 4096;
    limits.max_file_bytes = 1 << 20;
    limits.max_data_bytes = 1 << 20;
    if (argc > 3) limits.max_inodes = std::strtoull(argv[3], nullptr, 10);
    if (argc > 4) limits.allow_trusted = true;
    if (argc > 5) limits.allow_security = true;
    xjpak2::HeaderInfo information;
    int header_result = xjpak2::inspect_header(bytes.data(), bytes.size(), limits, information);
    if (header_result)
        assert(!information.record_count && !information.declared_inodes && !information.declared_data_bytes);
    if (argc > 6 && std::string(argv[6]) == "arena-errors")
    {
        assert(header_result == 0 && information.record_count != 0);
        xjpak2::Plan invalid;
        invalid.validated = true;
        assert(xjpak2::validate(bytes.data(), bytes.size(), limits,
                              {reinterpret_cast<xjpak2::Record *>(bytes.data()), records.size()}, invalid) ==
               xjpak2::Invalid);
        assert(!invalid.validated && !invalid.records);
        assert(xjpak2::validate(bytes.data(), bytes.size(), limits, {nullptr, records.size()}, invalid) ==
               xjpak2::Invalid);
        assert(xjpak2::validate(bytes.data(), bytes.size(), limits, {records.data(), 0}, invalid) ==
               xjpak2::TooBig);
        auto *misaligned = reinterpret_cast<xjpak2::Record *>(reinterpret_cast<uint8_t *>(records.data()) + 1);
        assert(xjpak2::validate(bytes.data(), bytes.size(), limits, {misaligned, records.size()}, invalid) ==
               xjpak2::Invalid);
        auto *wrapped = reinterpret_cast<const uint8_t *>(uintptr_t(-1) - 7);
        information.record_count = 123;
        assert(xjpak2::inspect_header(wrapped, 16, limits, information) == xjpak2::Invalid);
        assert(information.record_count == 0);
        limits.allow_v1 = false;
        assert(xjpak2::inspect_header(bytes.data(), bytes.size(), limits, information) == 0);
        std::puts("arena overlap/null/capacity/alignment/wrapped package/header reset passed");
        return 0;
    }
    xjpak2::Plan plan;
    int result = xjpak2::validate(bytes.data(), bytes.size(), limits, {records.data(), records.size()}, plan);
    int expected = std::atoi(argv[2]);
    if (argv[2][0] != 'a' && result != expected)
    {
        std::fprintf(stderr, "result=%d expected=%d path=%s\n", result, expected, argv[1]);
        return 1;
    }
    if (result)
    {
        assert(!plan.validated && !plan.records && !plan.count && !plan.inode_count && !plan.data_bytes);
        std::printf("REJECT %d invalid plan; zero target I/O API\n", result);
        return 0;
    }
    assert(plan.validated);
    std::printf("VALID %zu %llu %llu %u\n", plan.count, (unsigned long long)plan.inode_count,
                (unsigned long long)plan.data_bytes, unsigned(plan.legacy_v1));
    for (const auto *record = plan.records; record != plan.records + plan.count; ++record)
    {
        std::printf("ENTRY %u %llu %u %u %u %u %lld %u %u %zu %08x ", unsigned(record->kind),
                    (unsigned long long)record->object_id, record->metadata, record->mode, record->uid, record->gid,
                    (long long)record->mtime_seconds, record->mtime_nsec, record->xattr_count, record->payload.size,
                    xjpak2::crc32c(record->payload.data, record->payload.size));
        for (size_t i = 0; i < record->path.size; ++i) std::printf("%02x", record->path.data[i]);
        std::printf("\n");
    }
}
