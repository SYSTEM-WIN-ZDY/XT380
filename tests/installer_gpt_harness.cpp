// SPDX-License-Identifier: Apache-2.0
// Actual installer GPT writer with a recording backend; no production disk I/O.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

struct device_t
{
    uint64_t size;
    size_t sector_size;
    const char *drive_name;
};
static device_t disk;
static bool missing;
static unsigned calls, fail_at, failed_persistence;
struct Write
{
    uint64_t lba;
    uint32_t sectors, persisted;
    std::vector<uint8_t> bytes;
};
static std::vector<Write> writes;

static device_t *get_device(size_t id) { return id == 7 && !missing ? &disk : nullptr; }
template<typename... Arguments> static void write_serial_fmt(const char *, Arguments...) {}
static uint64_t nanoTime() { return 1730000000123456789ULL; }
static size_t device_write(size_t lba, size_t sectors, const void *data, int id)
{
    assert(id == 7 && data && sectors && disk.sector_size == 512);
    assert(lba <= disk.size / 512 && sectors <= disk.size / 512 - lba);
    assert(!fail_at || calls < fail_at); // Any request after a failure is a bug.
    ++calls;
    size_t bytes = sectors * 512;
    unsigned persisted = unsigned(bytes);
    if (calls == fail_at)
        persisted = failed_persistence == 0 ? 0 : failed_persistence == 1 ? unsigned(bytes / 2) : unsigned(bytes);
    const auto *source = static_cast<const uint8_t *>(data);
    writes.push_back({lba, uint32_t(sectors), persisted, {source, source + bytes}});
    return calls == fail_at ? 0 : sectors;
}

#define PADDING_UP(value, alignment) (((value) + (alignment) - 1) / (alignment) * (alignment))
#define GPT_HEADER_SIGNATURE "EFI PART"
#include "installer_gpt_production.inc"

static void put(std::ostream &output, uint64_t value, unsigned size)
{
    for (unsigned i = 0; i < size; ++i) output.put(char(value >> (i * 8)));
}

int main(int argc, char **argv)
{
    assert(argc == 10);
    disk = {std::stoull(argv[2]), size_t(std::stoull(argv[3])), "test-only"};
    uint64_t first = std::stoull(argv[4]), last = std::stoull(argv[5]);
    fail_at = unsigned(std::stoul(argv[6]));
    failed_persistence = unsigned(std::stoul(argv[7]));
    missing = std::stoul(argv[8]) != 0;
    bool expected = std::stoul(argv[9]) != 0;
    bool result = installer_write_gpt(7, first, last);
    assert(result == expected);
    std::ofstream output(argv[1], std::ios::binary);
    output.write("GPTTEST1", 8);
    put(output, result, 4);
    put(output, calls, 4);
    put(output, writes.size(), 4);
    for (const Write &write : writes)
    {
        put(output, write.lba, 8);
        put(output, write.sectors, 4);
        put(output, write.persisted, 4);
        output.write(reinterpret_cast<const char *>(write.bytes.data()), write.bytes.size());
    }
    assert(output.good());
    std::printf("installer GPT: result=%u calls=%u\n", unsigned(result), calls);
}
