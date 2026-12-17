// SPDX-License-Identifier: Apache-2.0
// Host-only integration of the original package importer and native formatter.
#include "../OpenXJ380/include/installer/ext4_import.h"
#include "../OpenXJ380/driver/fs/ext4/format.h"
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <vector>

using Bytes = std::vector<uint8_t>;
using xjinstaller::Ext4ImportPhase;

struct ProgressCheck
{
    xjinstaller::InstallProgress previous = {};
    unsigned calls = 0;
    static void update(void *opaque, const xjinstaller::InstallProgress &value)
    {
        auto &check = *static_cast<ProgressCheck *>(opaque);
        assert(value.total && value.completed <= value.total);
        assert(unsigned(value.stage) >= unsigned(check.previous.stage));
        if (value.stage == check.previous.stage)
            assert(value.total == check.previous.total && value.completed >= check.previous.completed);
        check.previous = value;
        ++check.calls;
    }
};

struct Event
{
    char kind;
    Ext4ImportPhase phase;
    uint64_t offset;
    size_t bytes;
};

struct Memory
{
    Bytes current, durable;
    std::vector<Event> events;
    const xjinstaller::Ext4ImportStatus *status = nullptr;
    uint64_t reads = 0, writes = 0, flushes = 0;
    int64_t cut = -1;
    bool failed = false, through = false;

    bool event(char kind, uint64_t offset = 0, size_t bytes = 0)
    {
        // A second callback after the first backend error is itself a failure.
        assert(!failed);
        events.push_back({kind, status ? status->phase : Ext4ImportPhase::Empty, offset, bytes});
        bool fail = int64_t(events.size() - 1) == cut;
        if (fail) failed = true;
        return !fail;
    }
};

static bool read_memory(void *context, uint64_t offset, void *output, size_t bytes)
{
    auto &memory = *static_cast<Memory *>(context);
    assert(offset <= memory.current.size() && bytes <= memory.current.size() - offset);
    ++memory.reads;
    if (!memory.event('R', offset, bytes)) return false;
    std::memcpy(output, memory.current.data() + offset, bytes);
    return true;
}

static bool write_memory(void *context, uint64_t offset, const void *input, size_t bytes)
{
    auto &memory = *static_cast<Memory *>(context);
    assert(offset <= memory.current.size() && bytes <= memory.current.size() - offset);
    ++memory.writes;
    bool good = memory.event('W', offset, bytes);
    size_t amount = good ? bytes : (memory.through ? bytes / 2 : 0);
    if (amount)
    {
        std::memcpy(memory.current.data() + offset, input, amount);
        if (memory.through) std::memcpy(memory.durable.data() + offset, input, amount);
    }
    return good;
}

static bool flush_memory(void *context)
{
    auto &memory = *static_cast<Memory *>(context);
    ++memory.flushes;
    bool good = memory.event('F');
    // The ambiguous failed-flush model is allowed to have persisted everything.
    if (good || memory.through) memory.durable = memory.current;
    return good;
}

static xjext4::WriteDevice device(Memory &memory)
{
    return {read_memory, write_memory, flush_memory, &memory, memory.current.size(), nullptr};
}

static void check_import_barriers(const Memory &memory, const xjext4::Performance &performance)
{
    // On a freshly formatted 4 KiB volume, opening probes Flush and sets
    // RECOVER in block zero. The next write publishes the journal anchor.
    uint64_t anchor = 0, anchors = 0, barriers = 0;
    for (const auto &event : memory.events)
    {
        if (event.kind == 'F') ++barriers;
        if (event.kind != 'W' || !event.offset) continue;
        if (!anchor) anchor = event.offset;
        if (event.offset != anchor) continue;
        assert(event.bytes == 4096);
        // Each anchor after the first follows a durable checkpoint. Clearing
        // an unknown commit slot needs one extra barrier before log writes.
        if (!anchors) assert(barriers == 2);
        else if (anchors == 1) assert(barriers == 5);
        else assert(barriers == 4 || barriers == 5);
        ++anchors;
        barriers = 0;
    }
    // Close writes the deferred empty anchor once, then clears RECOVER.
    assert(anchors == performance.transactions_committed + 1 && barriers == 2);
    assert(memory.flushes == performance.flush.calls + 3);
}

static Bytes load(const std::string &path)
{
    std::ifstream input(path, std::ios::binary);
    assert(input.good());
    return Bytes(std::istreambuf_iterator<char>(input), {});
}

static void save(const std::string &path, const Bytes &bytes)
{
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    assert(output.good());
}

struct Import
{
    std::vector<xjpak2::Record> records;
    std::vector<xjinstaller::Ext4ImportEntry> entries;
    std::unique_ptr<xjext4::WriteSession> writer = std::make_unique<xjext4::WriteSession>();
    std::unique_ptr<xjext4::WriteWorkspace> writer_workspace = std::make_unique<xjext4::WriteWorkspace>();
    std::unique_ptr<xjext4::Volume> volume = std::make_unique<xjext4::Volume>();
    std::unique_ptr<xjinstaller::Ext4ImportWorkspace> workspace =
        std::make_unique<xjinstaller::Ext4ImportWorkspace>();
    xjinstaller::Ext4ImportRequirements requirements{};

    explicit Import(size_t capacity = 1024) : records(capacity), entries(capacity)
    {
        workspace->records = records.data();
        workspace->entries = entries.data();
        workspace->capacity = capacity;
        workspace->writer = writer.get();
        workspace->writer_workspace = writer_workspace.get();
        workspace->read_volume = volume.get();
    }

    int prepare(const Bytes &package)
    {
        xjpak2::Limits limits;
        return xjinstaller::ext4_import_prepare(package.data(), package.size(), limits,
                                               *workspace, requirements);
    }
};

static int lookup(const xjext4::Volume &volume, const xjpak2::Span &path, xjext4::Inode &inode)
{
    int error = volume.read_inode(2, inode);
    for (size_t offset = 1; !error && offset < path.size;)
    {
        size_t end = offset;
        while (end < path.size && path.data[end] != '/') ++end;
        std::string name(reinterpret_cast<const char *>(path.data + offset), end - offset);
        xjext4::Inode child;
        error = volume.lookup(inode, name.c_str(), child);
        if (!error) inode = child;
        offset = end + 1;
    }
    return error;
}

static uint16_t get16(const uint8_t *p) { return uint16_t(p[0]) | uint16_t(p[1]) << 8; }
static uint32_t get32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

static void hash_bytes(uint64_t &hash, const void *value, size_t bytes)
{
    auto *raw = static_cast<const uint8_t *>(value);
    for (size_t index = 0; index < bytes; ++index) hash = (hash ^ raw[index]) * 1099511628211ULL;
}

// Checks inode-relative, non-following views. During an interrupted import each
// regular file is a committed prefix; its metadata need not be finalized yet.
static uint64_t verify(Memory &memory, Import &import, bool complete, uint64_t minimum_bytes = 0)
{
    xjext4::Volume volume;
    int error = volume.mount(read_memory, &memory, memory.current.size());
    if (error) std::cerr << "verify mount: " << error << '\n';
    assert(error == 0);
    uint64_t fingerprint = 1469598103934665603ULL, data_bytes = 0;
    const auto &plan = import.workspace->plan;
    std::vector<uint32_t> numbers(plan.count, 0);
    for (size_t index = 0; index < plan.count; ++index)
    {
        const auto &record = plan.records[index];
        xjext4::Inode inode{};
        error = lookup(volume, record.path, inode);
        if (!complete && error == -ENOENT) continue;
        if (error) std::cerr << "lookup " << index << ": " << error << '\n';
        assert(error == 0);
        numbers[index] = inode.number;
        const auto &canonical = record.kind == xjpak2::Kind::Hardlink ?
            plan.records[record.object_id - 1] : record;
        uint16_t type = canonical.kind == xjpak2::Kind::Directory ? 0040000 :
                        canonical.kind == xjpak2::Kind::Symlink ? 0120000 : 0100000;
        assert((inode.mode & 0170000) == type);
        if (complete)
        {
            assert((inode.mode & 07777) == canonical.mode);
            assert(inode.uid == canonical.uid && inode.gid == canonical.gid);
            assert(inode.mtime == uint64_t(canonical.mtime_seconds));
            assert(inode.mtime_nsec == canonical.mtime_nsec);
        }
        if (type != 0040000)
        {
            assert(inode.size <= canonical.payload.size);
            if (complete || type == 0120000) assert(inode.size == canonical.payload.size);
            Bytes bytes(size_t(inode.size));
            size_t done = 0;
            assert(volume.read(inode, 0, bytes.data(), bytes.size(), done) == 0 && done == bytes.size());
            assert(std::equal(bytes.begin(), bytes.end(), canonical.payload.data));
            hash_bytes(fingerprint, bytes.data(), bytes.size());
            if (record.kind == xjpak2::Kind::Regular) data_bytes += done;
        }
        if (complete)
        {
            const uint8_t *attribute = canonical.xattrs.data;
            for (unsigned ordinal = 0; ordinal < canonical.xattr_count; ++ordinal)
            {
                unsigned name_size = get16(attribute), value_size = get32(attribute + 4);
                std::string name(reinterpret_cast<const char *>(attribute + 8), name_size);
                const uint8_t *expected = attribute + 8 + name_size;
                Bytes bytes(value_size);
                size_t required = 0;
                assert(volume.get_xattr(inode.number, name.c_str(), bytes.data(), bytes.size(), required) == 0);
                assert(required == value_size && std::equal(bytes.begin(), bytes.end(), expected));
                attribute = expected + value_size;
            }
        }
        hash_bytes(fingerprint, record.path.data, record.path.size);
        hash_bytes(fingerprint, &inode.number, sizeof inode.number);
        hash_bytes(fingerprint, &inode.mode, sizeof inode.mode);
        hash_bytes(fingerprint, &inode.links, sizeof inode.links);
        hash_bytes(fingerprint, &inode.size, sizeof inode.size);
        hash_bytes(fingerprint, &inode.uid, sizeof inode.uid);
        hash_bytes(fingerprint, &inode.gid, sizeof inode.gid);
        hash_bytes(fingerprint, &inode.mtime, sizeof inode.mtime);
        hash_bytes(fingerprint, &inode.mtime_nsec, sizeof inode.mtime_nsec);
    }
    for (size_t index = 0; index < plan.count; ++index)
        if (plan.records[index].kind == xjpak2::Kind::Hardlink && numbers[index])
        {
            uint32_t identity = numbers[plan.records[index].object_id - 1];
            assert(identity && identity == numbers[index]);
        }
    xjext4::Inode root{}, lost_found{};
    assert(volume.read_inode(2, root) == 0);
    assert(volume.lookup(root, "lost+found", lost_found) == 0 && lost_found.number == 11);
    assert(data_bytes >= minimum_bytes);
    std::cout << "VIEW " << fingerprint << " BYTES " << data_bytes << '\n';
    return fingerprint;
}

static void format_image(const char *path, uint64_t mib, uint32_t journal)
{
    Memory memory;
    memory.current.resize(size_t(mib * 1024 * 1024));
    memory.durable = memory.current;
    xjext4::FormatOptions options{};
    for (unsigned index = 0; index < 16; ++index) options.uuid[index] = uint8_t(97 + index);
    options.time_seconds = 1730000000;
    options.journal_mib = journal;
    std::memcpy(options.label, "IMPORT-NATIVE", 13);
    auto workspace = std::make_unique<xjext4::FormatWorkspace>();
    xjext4::FormatGeometry geometry{};
    xjext4::Ext4FormatDevice io{&memory, read_memory, write_memory, flush_memory, memory.current.size()};
    assert(xjext4::plan_format(io, options, *workspace, geometry) == 0);
    assert(memory.events.empty());
    assert(xjext4::format(io, options, *workspace, geometry) == 0);
    save(path, memory.durable);
    std::cout << "FORMATTED " << geometry.free_blocks << ' ' << geometry.inodes - 11 << '\n';
}

int main(int argc, char **argv)
{
    assert(argc >= 3);
    const std::string command = argv[1];
    if (command == "format")
    {
        assert(argc == 5);
        format_image(argv[2], std::stoull(argv[3]), unsigned(std::stoul(argv[4])));
        return 0;
    }
    const Bytes package = load(argv[2]);
    if (command == "prepare-count")
    {
        assert(argc == 4);
        xjpak2::HeaderInfo header;
        xjpak2::Limits limits;
        assert(xjpak2::inspect_header(package.data(), package.size(), limits, header) == 0);
        auto import = std::make_unique<Import>(header.record_count);
        int result = import->prepare(package);
        assert(result == std::stoi(argv[3]));
        std::cout << "PURE PREPARE COUNT " << header.record_count << " RESULT " << result << '\n';
        return 0;
    }
    if (command == "arena-refusals")
    {
        const Bytes original = package;
        for (unsigned kind = 0; kind < 6; ++kind)
        {
            auto import = std::make_unique<Import>();
            auto &work = *import->workspace;
            if (kind == 0) work.entries = reinterpret_cast<xjinstaller::Ext4ImportEntry *>(work.records);
            if (kind == 1)
                work.entries = reinterpret_cast<xjinstaller::Ext4ImportEntry *>(const_cast<uint8_t *>(package.data()));
            if (kind == 2) work.entries = reinterpret_cast<xjinstaller::Ext4ImportEntry *>(&work);
            if (kind == 3)
                work.entries = reinterpret_cast<xjinstaller::Ext4ImportEntry *>(
                    reinterpret_cast<uint8_t *>(work.entries) + 1);
            if (kind == 4)
                work.entries = reinterpret_cast<xjinstaller::Ext4ImportEntry *>(UINTPTR_MAX - 15);
            if (kind == 5)
                work.records = reinterpret_cast<xjpak2::Record *>(const_cast<uint8_t *>(package.data()));
            assert(import->prepare(package) == -EINVAL);
            Memory memory;
            xjinstaller::Ext4ImportStatus status{};
            assert(xjinstaller::ext4_import_apply_fresh(device(memory), 1730000001, work, status) < 0);
            assert(memory.events.empty() && package == original);
        }
        std::cout << "6 ARENA REFUSALS ZERO TARGET IO PACKAGE UNCHANGED\n";
        return 0;
    }
    auto import = std::make_unique<Import>();
    int result = import->prepare(package);
    if (command == "reject")
    {
        assert(argc == 4);
        int expected = std::stoi(argv[3]);
        if (result != expected) std::cerr << "prepare " << result << " expected " << expected << '\n';
        assert(result == expected && result < 0);
        Memory memory;
        xjinstaller::Ext4ImportStatus status{};
        assert(xjinstaller::ext4_import_apply_fresh(device(memory), 1730000001,
                                                   *import->workspace, status) < 0);
        assert(memory.events.empty());
        std::cout << "REJECT " << result << " ZERO TARGET IO\n";
        return 0;
    }
    if (result) std::cerr << "prepare result " << result << '\n';
    assert(result == 0);
    if (command == "budget")
    {
        // Package preparation and both capacity checks run before the native
        // formatter's destructive phase, using its exact planned free counts.
        Memory memory;
        xjext4::FormatOptions options{};
        for (unsigned index = 0; index < 16; ++index) options.uuid[index] = uint8_t(97 + index);
        options.time_seconds = 1730000000;
        options.journal_mib = 4;
        auto work = std::make_unique<xjext4::FormatWorkspace>();
        xjext4::FormatGeometry geometry{};
        xjext4::Ext4FormatDevice io{&memory, read_memory, write_memory, flush_memory, 32ULL * 1024 * 1024};
        assert(xjext4::plan_format(io, options, *work, geometry) == 0 && memory.events.empty());
        assert(xjinstaller::ext4_import_check_budget(import->requirements, 4096, geometry.free_blocks,
                                                    geometry.inodes - 11) == 0);
        assert(xjinstaller::ext4_import_check_budget(import->requirements, 4096, UINT64_MAX, UINT32_MAX) == 0);
        assert(xjinstaller::ext4_import_check_budget(import->requirements, 1024, UINT64_MAX, UINT32_MAX) < 0);
        assert(xjinstaller::ext4_import_check_budget(import->requirements, 4096, 0, UINT32_MAX) == -ENOSPC);
        assert(xjinstaller::ext4_import_check_budget(import->requirements, 4096, UINT64_MAX, 0) == -ENOSPC);
        assert(memory.events.empty());
        std::cout << "PURE BUDGET " << import->requirements.blocks << ' ' << import->requirements.new_inodes << '\n';
        return 0;
    }
    assert(argc >= 4);
    Memory memory;
    memory.current = memory.durable = load(argv[3]);
    if (command == "inspect" || command == "inspect-partial")
    {
        verify(memory, *import, command == "inspect");
        return 0;
    }
    if (command == "recover")
    {
        assert(argc == 5);
        auto writer = std::make_unique<xjext4::WriteSession>();
        auto workspace = std::make_unique<xjext4::WriteWorkspace>();
        int error = writer->open(device(memory), *workspace);
        if (error) std::cerr << "recovery open " << error << '\n';
        assert(error == 0 && writer->close() == 0);
        verify(memory, *import, false);
        save(argv[4], memory.durable);
        return 0;
    }
    auto io = device(memory);
    if (command == "target-reject")
    {
        assert(argc == 5);
        const std::string kind = argv[4];
        if (kind == "read") io.read = nullptr;
        else if (kind == "write") io.write = nullptr;
        else if (kind == "flush") io.flush = nullptr;
        else if (kind == "geometry") io.bytes -= 4096;
        else if (kind == "capacity") import->workspace->capacity = 0;
        else if (kind == "nonfresh" || kind == "lostfound-content" || kind == "dirty")
        {
            auto writer = std::make_unique<xjext4::WriteSession>();
            auto workspace = std::make_unique<xjext4::WriteWorkspace>();
            assert(writer->open(io, *workspace) == 0);
            xjext4::Inode inode{};
            if (kind != "dirty")
                assert(writer->create(kind == "nonfresh" ? 2 : 11, "existing", 0100644, 0, 0,
                                      1730000001, inode) == 0);
            if (kind != "dirty") assert(writer->close() == 0);
        }
        else assert(false);
        memory.reads = memory.writes = memory.flushes = 0;
        memory.events.clear();
        const Bytes previous = memory.current;
        xjinstaller::Ext4ImportStatus status{};
        result = xjinstaller::ext4_import_apply_fresh(io, 1730000001, *import->workspace, status);
        if (result >= 0) std::cerr << "unexpected target acceptance: " << kind << '\n';
        assert(result < 0 && !status.writer_started && !memory.writes && !memory.flushes);
        assert(memory.current == previous);
        std::cout << "TARGET REJECT " << kind << ' ' << result << " ZERO WRITES AND FLUSHES\n";
        return 0;
    }
    const bool fault = command == "fault";
    if (fault)
    {
        assert(argc == 7);
        memory.cut = std::stoll(argv[5]);
        memory.through = std::stoi(argv[6]) != 0;
    }
    else assert(command == "apply" && argc == 5);
    xjext4::Performance performance{};
    io.performance = &performance;
    memory.status = &import->workspace->status;
    xjinstaller::Ext4ImportStatus status{};
    ProgressCheck progress;
    xjinstaller::ProgressObserver observer{ProgressCheck::update, &progress};
    result = xjinstaller::ext4_import_apply_fresh(io, 1730000010, *import->workspace, status, nullptr, &observer);
    if (fault)
    {
        if (result != -EIO) std::cerr << "fault result " << result << " at " << memory.cut << '\n';
        assert(result == -EIO && memory.failed && status.io_failed && import->workspace->stopped);
        assert(!status.complete && memory.events.size() == size_t(memory.cut + 1));
        const size_t calls = memory.events.size();
        xjinstaller::Ext4ImportStatus again{};
        assert(xjinstaller::ext4_import_apply_fresh(io, 1730000011, *import->workspace, again) < 0);
        assert(memory.events.size() == calls);
        save(argv[4], memory.durable);
        std::cout << "CUT " << memory.cut << " MODEL " << memory.through << " COMMITTED "
                  << status.data_bytes_committed << " FIRST ERROR STOP REAPPLY ZERO IO\n";
        return 0; // Failed sessions and their context outlive all possible work.
    }
    if (result) std::cerr << "apply result " << result << " phase " << unsigned(status.phase)
                          << " record " << status.last_record << '\n';
    assert(result == 0 && status.complete && !status.writer_open && !status.io_failed);
    assert(progress.calls && progress.previous.stage == xjinstaller::InstallStage::Metadata &&
            progress.previous.completed == progress.previous.total);
    assert(status.data_bytes_committed == import->workspace->plan.data_bytes);
    unsigned canonical = 0;
    for (size_t i = 0; i < import->workspace->plan.count; ++i)
        canonical += import->workspace->records[i].kind != xjpak2::Kind::Hardlink;
    assert(performance.attributes_committed == canonical && performance.attribute_requests == canonical);
    assert(performance.attributes.calls == (canonical + 63) / 64);
    check_import_barriers(memory, performance);
    assert(performance.payload_bytes_committed == status.data_bytes_committed);
    assert(performance.target_read.calls == memory.reads && performance.target_write.calls == memory.writes &&
           performance.target_flush.calls == memory.flushes);
    uint64_t symlinks = 0;
    for (size_t i = 0; i < import->workspace->plan.count; ++i)
        symlinks += import->workspace->records[i].kind == xjpak2::Kind::Symlink;
    assert(performance.create.calls + performance.small_files_committed + symlinks == status.inodes_created);
    assert(performance.cache_hits);
    std::cout << "SMALL_BATCHES " << performance.small_batches_committed << " FILES "
              << performance.small_files_committed << " ATTEMPTS " << performance.small_create.calls << '\n';
    std::cout << "ATTRIBUTE_BATCHES " << performance.attributes.calls << " INODES " << canonical
              << " COMMITS " << performance.transactions_committed << " JOURNAL_FLUSHES "
              << performance.flush.calls << '\n';
    memory.status = nullptr;
    const size_t import_calls = memory.events.size();
    verify(memory, *import, true);
    save(argv[4], memory.durable);
    std::set<size_t> cuts;
    for (char kind : {'R', 'W', 'F'})
        for (size_t index = 0; index < import_calls; ++index)
            if (memory.events[index].kind == kind) { cuts.insert(index); break; }
    for (auto phase : {Ext4ImportPhase::Opening, Ext4ImportPhase::RegularData, Ext4ImportPhase::Hardlinks,
                       Ext4ImportPhase::Metadata, Ext4ImportPhase::Times, Ext4ImportPhase::Closing})
    {
        std::vector<size_t> writes, flushes;
        for (size_t index = 0; index < import_calls; ++index)
            if (memory.events[index].phase == phase)
            {
                if (memory.events[index].kind == 'W') writes.push_back(index);
                if (memory.events[index].kind == 'F') flushes.push_back(index);
            }
        if (!writes.empty()) cuts.insert(writes[writes.size() / 2]);
        if (!flushes.empty() && (phase == Ext4ImportPhase::Closing || phase == Ext4ImportPhase::RegularData))
            cuts.insert(flushes[flushes.size() / 2]);
    }
    std::cout << "CUTS";
    for (size_t cut : cuts)
        std::cout << ' ' << cut << ':' << memory.events[cut].kind << ':' << unsigned(memory.events[cut].phase);
    std::cout << "\nIMPORTED " << status.data_bytes_committed << " bytes; " << memory.writes
              << " writes, " << memory.flushes << " flushes\n";
}
