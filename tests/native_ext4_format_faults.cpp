// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/driver/fs/ext4/format.h"
#include "../OpenXJ380/driver/fs/ext4/native.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <vector>

using Bytes = std::vector<uint8_t>;
struct Memory
{
    Bytes current, durable;
    std::vector<bool> events;
    xjext4::FormatGeometry *geometry = nullptr;
    unsigned reads = 0, writes = 0, flushes = 0, calls = 0;
    int cut = -1;
    bool failed = false, through = false, fail_full = false, fail_half = false;
};

static uint16_t le16(const uint8_t *p) { return uint16_t(p[0]) | uint16_t(p[1]) << 8; }
static bool read_memory(void *context, uint64_t offset, void *output, size_t count)
{
    auto &memory = *static_cast<Memory *>(context);
    assert(!memory.failed && offset <= memory.current.size() && count <= memory.current.size() - offset);
    ++memory.reads;
    std::memcpy(output, memory.current.data() + offset, count);
    return true;
}

static bool write_memory(void *context, uint64_t offset, const void *input, size_t count)
{
    auto &memory = *static_cast<Memory *>(context);
    assert(!memory.failed && offset <= memory.current.size() && count <= memory.current.size() - offset);
    size_t where = offset == 0 ? 1024 : 0;
    auto *raw = static_cast<const uint8_t *>(input);
    if (count >= where + 1024 && le16(raw + where + 0x38) == 0xef53 && le16(raw + where + 0x3a) == 1)
        assert(memory.geometry->metadata_durable && memory.geometry->publication_started);
    ++memory.writes;
    memory.events.push_back(false);
    bool fail = int(memory.calls++) == memory.cut;
    if (!fail || memory.fail_full || memory.fail_half)
    {
        size_t amount = fail && memory.fail_half ? count / 2 : count;
        std::memcpy(memory.current.data() + offset, input, amount);
        if (memory.through || (fail && (memory.fail_full || memory.fail_half)))
            std::memcpy(memory.durable.data() + offset, input, amount);
    }
    memory.failed = fail;
    return !fail;
}

static bool flush_memory(void *context)
{
    auto &memory = *static_cast<Memory *>(context);
    assert(!memory.failed);
    ++memory.flushes;
    memory.events.push_back(true);
    bool fail = int(memory.calls++) == memory.cut;
    if (!fail || memory.fail_full) memory.durable = memory.current;
    memory.failed = fail;
    return !fail;
}

static xjext4::Ext4FormatDevice interface(Memory &memory, uint64_t bytes = 32ULL * 1024 * 1024)
{
    return {&memory, read_memory, write_memory, flush_memory, bytes};
}

static xjext4::FormatOptions options()
{
    xjext4::FormatOptions result{};
    for (unsigned i = 0; i < 16; ++i) result.uuid[i] = uint8_t(33 + i);
    result.time_seconds = 1730000000;
    result.journal_mib = 4;
    std::memcpy(result.label, "XJ380-FAULT", 11);
    return result;
}

static Bytes load(const char *path)
{
    std::ifstream input(path, std::ios::binary);
    assert(input.good());
    return Bytes(std::istreambuf_iterator<char>(input), {});
}

static void save(const std::string &path, const Bytes &bytes)
{
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    assert(output.good());
}

static void bad_parameters(xjext4::FormatWorkspace &work)
{
    for (unsigned kind = 0; kind < 13; ++kind)
    {
        Memory memory;
        xjext4::FormatGeometry geometry{};
        geometry.metadata_durable = geometry.publication_started = geometry.primary_attempted = true;
        auto io = interface(memory);
        auto opt = options();
        switch (kind)
        {
        case 0: io.bytes -= 1; break;
        case 1: io.bytes = 31 * 1024 * 1024; break;
        case 2: io.bytes = 16384ULL * 1024 * 1024 + 4096; break;
        case 3: opt.journal_mib = 0; break;
        case 4: opt.journal_mib = 3; break;
        case 5: opt.journal_mib = 33; break;
        case 6: opt.journal_mib = 32; break; // 32 MiB journal does not fit a 32 MiB FS.
        case 7: std::memset(opt.uuid, 0, 16); break;
        case 8: opt.time_seconds = 0x380000000ULL; break;
        case 9: io.read = nullptr; break;
        case 10: io.write = nullptr; break;
        case 11: io.flush = nullptr; break;
        case 12: io.bytes = 128ULL * 1024 * 1024 + 4096; break; // Incomplete mandatory backup range.
        }
        assert(xjext4::plan_format(io, opt, work, geometry) < 0);
        assert(!memory.reads && !memory.writes && !memory.flushes && !memory.calls);
        assert(!geometry.metadata_durable && !geometry.publication_started && !geometry.primary_attempted);
        geometry.metadata_durable = geometry.publication_started = geometry.primary_attempted = true;
        assert(xjext4::format(io, opt, work, geometry) < 0);
        assert(!memory.reads && !memory.writes && !memory.flushes && !memory.calls);
        assert(!geometry.metadata_durable && !geometry.publication_started && !geometry.primary_attempted);
    }
    std::cout << "13 invalid parameter/geometry cases rejected with zero I/O\n";
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    const Bytes original = load(argv[1]);
    assert(original.size() == 32U * 1024 * 1024);
    auto work = std::make_unique<xjext4::FormatWorkspace>();
    bad_parameters(*work);
    auto opt = options();
    xjext4::FormatGeometry geometry{};
    Memory full;
    full.current = full.durable = original;
    full.geometry = &geometry;
    assert(xjext4::format(interface(full), opt, *work, geometry) == 0);
    const unsigned calls = full.calls;
    std::set<unsigned> cuts{0, 1, calls / 3, calls / 2, calls - 4, calls - 3, calls - 2, calls - 1};
    unsigned states = 0, old_valid = 0, new_valid = 0, invalid = 0;
    assert(full.events.front()); // The first operation is a non-destructive flush preflight.
    for (unsigned model = 0; model < 4; ++model)
    {
        for (unsigned cut : cuts)
        {
            Memory memory;
            memory.current = memory.durable = original;
            memory.geometry = &geometry;
            memory.cut = int(cut);
            memory.through = model == 1 || model == 3;
            memory.fail_full = model == 2;
            memory.fail_half = model == 3;
            int error = xjext4::format(interface(memory), opt, *work, geometry);
            assert(error == -EIO && memory.failed && memory.calls == cut + 1);
            if (!cut)
                assert(!memory.reads && !memory.writes && memory.flushes == 1 &&
                       memory.current == original && memory.durable == original &&
                       !geometry.metadata_durable && !geometry.publication_started && !geometry.primary_attempted);
            const auto *super = memory.durable.data() + 1024;
            bool valid = le16(super + 0x38) == 0xef53 && le16(super + 0x3a) == 1;
            if (valid)
            {
                bool fresh = !std::memcmp(super + 0x68, opt.uuid, 16);
                if (fresh)
                {
                    assert(geometry.metadata_durable && geometry.primary_attempted);
                    ++new_valid;
                }
                else
                {
                    // No metadata write follows a failed invalidation phase.
                    assert(!geometry.metadata_durable && memory.durable == original);
                    ++old_valid;
                }
                save(std::string(argv[2]) + "/valid-model" + std::to_string(model) + "-cut" +
                     std::to_string(cut) + ".img", memory.durable);
            }
            else
            {
                ++invalid;
                memory.current = memory.durable;
                memory.failed = false; // A new offline lifetime may inspect the crash state.
                xjext4::Volume volume{};
                assert(volume.mount(read_memory, &memory, memory.current.size()) < 0);
            }
            ++states;
        }
    }
    assert(states == 32 && old_valid && new_valid && invalid);
    std::cout << states << " formatter failure states: " << invalid << " unpublished, " << old_valid
              << " intact old FS, " << new_valid << " complete durable new FS; first error stops all I/O\n";
}
