// SPDX-License-Identifier: Apache-2.0
// Production attribute batches, observed durable media, and independent Linux replay.
#pragma push_macro("main")
#undef main
#define main original_namespace_main
#include "native_ext4_namespace_harness.cpp"
#undef main
#pragma pop_macro("main")
#include <chrono>

namespace {

constexpr uint64_t timestamp = 1730000900;

struct Event
{
    char kind;
    uint64_t offset;
    Size bytes;
};

struct BatchDevice
{
    std::vector<uint8_t> current, durable;
    std::vector<Event> events;
    Size cut = Size(-1);
    unsigned model = 0;
    bool failed = false;

    explicit BatchDevice(const std::vector<uint8_t> &bytes) : current(bytes), durable(bytes) {}
};

// These short runs start with a clean journal. A previous commit at the
// same slot survives only when all intervening transactions were shorter.
// Check each transaction against the device trace independently of the
// journal's slot bitmap and the cumulative performance counters.
struct BatchBarriers
{
    std::vector<uint64_t> sizes;
    uint64_t blocks = 0, flushes = 0;
    size_t next_event = 0;

    void check(const Performance &performance, const BatchDevice &disk)
    {
        uint64_t images = performance.blocks_committed - blocks;
        require(images && performance.transactions_committed == sizes.size() + 1, "one commit per operation");
        auto prior = sizes.rbegin();
        while (prior != sizes.rend() && *prior < images) ++prior;
        bool reused = prior != sizes.rend() && *prior == images;
        unsigned barriers = 0;
        while (next_event < disk.events.size())
            if (disk.events[next_event++].kind == 'F') ++barriers;
        require(barriers == (reused ? 4U : 5U), "four barriers plus a clear for an unknown commit slot");
        flushes += barriers;
        require(performance.flush.calls == flushes, "flush counter agrees with device events");
        sizes.push_back(images);
        blocks = performance.blocks_committed;
    }
};

bool batch_read(void *opaque, uint64_t offset, void *output, Size bytes)
{
    auto &disk = *static_cast<BatchDevice *>(opaque);
    require(!disk.failed, "read after backend failure");
    if (offset > disk.current.size() || bytes > disk.current.size() - offset) return false;
    memcpy(output, disk.current.data() + offset, bytes);
    return true;
}

bool batch_write(void *opaque, uint64_t offset, const void *input, Size bytes)
{
    auto &disk = *static_cast<BatchDevice *>(opaque);
    require(!disk.failed, "write after backend failure");
    require(offset <= disk.current.size() && bytes <= disk.current.size() - offset, "write bounds");
    bool fail = disk.events.size() == disk.cut;
    disk.events.push_back({'W', offset, bytes});
    if (!fail || disk.model == 1)
    {
        memcpy(disk.current.data() + offset, input, bytes);
        if (disk.model == 1 || disk.model == 3) memcpy(disk.durable.data() + offset, input, bytes);
    }
    if (fail && (disk.model == 2 || disk.model == 3))
    {
        // The failed multi-block request can persist only a sector prefix or
        // alternating sectors. No assumption that a whole request is atomic.
        const auto *source = static_cast<const uint8_t *>(input);
        for (Size i = 0; i < bytes; i += 512)
        {
            if ((disk.model == 2 && i) || (disk.model == 3 && (i / 512) % 2)) continue;
            Size amount = bytes - i < 512 ? bytes - i : 512;
            memcpy(disk.current.data() + offset + i, source + i, amount);
            memcpy(disk.durable.data() + offset + i, source + i, amount);
        }
    }
    disk.failed = fail;
    return !fail;
}

bool batch_flush(void *opaque)
{
    auto &disk = *static_cast<BatchDevice *>(opaque);
    require(!disk.failed, "flush after backend failure");
    bool fail = disk.events.size() == disk.cut;
    disk.events.push_back({'F', 0, 0});
    if (!fail || disk.model == 1) disk.durable = disk.current;
    disk.failed = fail;
    return !fail;
}

WriteDevice batch_io(BatchDevice &disk, Performance *performance = nullptr)
{
    return {batch_read, batch_write, batch_flush, &disk, disk.current.size(), performance};
}

uint64_t monotonic(void *)
{
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::vector<uint8_t> load_image(const char *path)
{
    std::ifstream file(path, std::ios::binary);
    require(bool(file), "read fixture");
    return {(std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>()};
}

std::string filename(unsigned index)
{
    char name[32];
    snprintf(name, sizeof(name), "file-%04u", index);
    return name;
}

std::vector<AttributeChange> changes_for(WriteSession &session, unsigned count, unsigned stride)
{
    std::vector<AttributeChange> changes(count);
    for (unsigned i = 0; i < count; ++i)
    {
        auto &change = changes[i];
        change.inode = find(session, 2, filename(i * stride).c_str()).number;
        change.update.mask = kAttributeMode | kAttributeUid | kAttributeGid | kAttributeAtime | kAttributeMtime;
        change.update.mode = 06754;
        change.update.uid = 70000 + i;
        change.update.gid = 80000 + i;
        change.update.atime_seconds = -1;
        change.update.atime_nanoseconds = 999999999;
        change.update.mtime_seconds = 0x80000000LL;
        change.update.mtime_nanoseconds = 123456789;
    }
    return changes;
}

std::vector<Inode> inode_states(WriteSession &session, const std::vector<AttributeChange> &changes)
{
    std::vector<Inode> result(changes.size());
    for (Size i = 0; i < changes.size(); ++i)
        require(session.view().read_inode(changes[i].inode, result[i]) == 0, "read target metadata");
    return result;
}

bool same_attributes(const Inode &a, const Inode &b)
{
    return a.mode == b.mode && a.uid == b.uid && a.gid == b.gid && a.atime == b.atime &&
           a.atime_nsec == b.atime_nsec && a.mtime == b.mtime && a.mtime_nsec == b.mtime_nsec &&
           a.ctime == b.ctime && a.ctime_nsec == b.ctime_nsec;
}

bool new_attributes(const Inode &inode, const AttributeUpdate &update)
{
    return (inode.mode & 07777) == update.mode && inode.uid == update.uid && inode.gid == update.gid &&
           int64_t(inode.atime) == update.atime_seconds && inode.atime_nsec == update.atime_nanoseconds &&
           inode.mtime == uint64_t(update.mtime_seconds) && inode.mtime_nsec == update.mtime_nanoseconds &&
           inode.ctime == timestamp && inode.ctime_nsec == 0;
}

bool check_atomic(WriteSession &session, const std::vector<AttributeChange> &changes,
                  const std::vector<Inode> &before)
{
    auto after = inode_states(session, changes);
    bool all_old = true, all_new = true;
    for (Size i = 0; i < changes.size(); ++i)
    {
        all_old &= same_attributes(after[i], before[i]);
        all_new &= new_attributes(after[i], changes[i].update);
        require(after[i].size == before[i].size && after[i].links == before[i].links &&
                after[i].flags == before[i].flags, "mapping and links unchanged");
    }
    require(all_old || all_new, "batch recovered as mixed old/new inode attributes");
    return all_new;
}

void print_performance(const char *mode, const Performance &p, uint64_t elapsed)
{
    std::cout << "PERF {\"mode\":\"" << mode << "\",\"commits\":" << p.transactions_committed
              << ",\"blocks\":" << p.blocks_committed << ",\"capacity\":" << p.capacity_committed
              << ",\"peak\":" << p.peak_transaction_blocks << ",\"flushes\":" << p.flush.calls
              << ",\"writes\":" << p.device_write_calls << ",\"write_bytes\":" << p.device_write_bytes
              << ",\"attributes\":" << p.attributes_committed << ",\"attribute_calls\":" << p.attributes.calls
              << ",\"cache_hits\":" << p.cache_hits << ",\"cache_misses\":" << p.cache_misses
              << ",\"validation_ns\":" << p.validation.nanoseconds << ",\"flush_ns\":" << p.flush.nanoseconds
              << ",\"attributes_ns\":" << p.attributes.nanoseconds << ",\"elapsed_ns\":" << elapsed << "}\n";
}

void rejection_checks(WriteSession &session, BatchDevice &disk, const std::vector<AttributeChange> &valid,
                       const std::vector<Inode> &before, unsigned capacity)
{
    Size events = disk.events.size();
    require(session.set_attributes_batch(nullptr, 0, UINT64_MAX) == 0, "empty batch");
    require(session.set_attributes_batch(nullptr, 1, timestamp) == -EINVAL, "null nonempty batch");
    auto invalid = valid;
    invalid.resize(capacity + 1, invalid[0]);
    require(session.set_attributes_batch(invalid.data(), capacity + 1, timestamp) == -E2BIG, "bounded requests");
    invalid = valid;
    invalid.back().update.mask = 32;
    require(session.set_attributes_batch(invalid.data(), unsigned(invalid.size()), timestamp) == -EINVAL,
            "invalid last mask");
    invalid = valid;
    invalid.back().update.mtime_nanoseconds = 1000000000;
    require(session.set_attributes_batch(invalid.data(), unsigned(invalid.size()), timestamp) == -EINVAL,
            "invalid last time");
    invalid = valid;
    invalid.back().inode = 8;
    require(session.set_attributes_batch(invalid.data(), unsigned(invalid.size()), timestamp) == -EINVAL,
            "journal inode cancels previous edits");
    invalid.back().inode = find(session, 2, "locked").number;
    require(session.set_attributes_batch(invalid.data(), unsigned(invalid.size()), timestamp) == -EPERM,
            "immutable last inode cancels previous edits");
    require(disk.events.size() == events && !session.failed(), "semantic rejection performs no writes or flushes");
    auto after = inode_states(session, valid);
    for (Size i = 0; i < before.size(); ++i) require(same_attributes(after[i], before[i]), "canceled batch invisible");
    AttributeChange no_op = {};
    require(session.set_attributes_batch(&no_op, 1, UINT64_MAX) == 0 && disk.events.size() == events, "zero mask");
}

} // namespace

int main(int argc, char **argv)
{
    require(argc >= 4, "fixture output mode [cut model]");
    auto original = load_image(argv[1]);
    std::string mode = argv[3];
    auto workspace = std::make_unique<WriteWorkspace>();
    auto session = std::make_unique<WriteSession>();
    Performance performance{};
    performance.now = monotonic;
    BatchDevice disk(original);
    unsigned block_size = 1024U << original[1024 + 24];
    unsigned capacity = block_size == 4096 ? Journal::kExtendedUpdates : Journal::kMaximumUpdates;
    WriteDevice device = batch_io(disk, mode == "unprofiled" ? nullptr : &performance);
    require(session->open(device, *workspace, nullptr, nullptr, nullptr, capacity) == 0, "fixture open");
    unsigned count = mode == "serial" || mode == "batched" ? 1024 : capacity;
    auto changes = changes_for(*session, count, count == 1024 ? 1 : 16);
    auto before = inode_states(*session, changes);
    if (mode == "bounds") rejection_checks(*session, disk, changes, before, capacity);
    if (mode == "inspect")
    {
        BatchDevice other(load_image(argv[2]));
        auto reader = std::make_unique<WriteSession>();
        auto other_workspace = std::make_unique<WriteWorkspace>();
        require(reader->open(batch_io(other), *other_workspace) == 0, "independent replay view");
        bool changed = check_atomic(*reader, changes, before);
        std::cout << "STATE " << (changed ? "new" : "old") << '\n';
        return 0;
    }
    performance = {};
    performance.now = monotonic;
    disk.events.clear();
    if (mode == "cut")
    {
        require(argc == 6, "cut index model");
        disk.cut = std::stoull(argv[4]);
        disk.model = unsigned(std::stoul(argv[5]));
    }
    BatchBarriers barriers;
    uint64_t start = monotonic(nullptr);
    int error = 0;
    for (unsigned first = 0; first < count && !error;)
    {
        unsigned amount = mode == "serial" ? 1 : (count - first < capacity ? count - first : capacity);
        error = session->set_attributes_batch(changes.data() + first, amount, timestamp);
        if (!error && mode != "unprofiled") barriers.check(performance, disk);
        first += amount;
    }
    uint64_t elapsed = monotonic(nullptr) - start;
    Performance observed = performance;
    bool acknowledged = !error;
    if (!error) error = session->close();
    if (mode == "cut")
    {
        require(error == -EIO && disk.failed && session->failed(), "injected failure must latch");
        Size stopped = disk.events.size();
        require(session->sync() == -EIO && session->close() == -EIO &&
                session->set_attributes_batch(changes.data(), capacity, timestamp) == -EIO &&
                disk.events.size() == stopped, "failed session performs no cleanup/retry I/O");
        save_sparse(std::string(argv[2]) + ".crash.img", disk.durable);
        disk.current = disk.durable;
        disk.failed = false;
        disk.cut = Size(-1);
        session = std::make_unique<WriteSession>();
        // Recovery must accept extended records even with the ordinary 16-image writer.
        Size recovery_events = disk.events.size();
        int recovered = session->open(batch_io(disk), *workspace);
        if (recovered)
        {
            const auto &failed = disk.events[std::stoull(argv[4])];
            bool torn_metadata = disk.model >= 2 && failed.kind == 'W' &&
                                 (std::stoull(argv[4]) == 4 || failed.offset == 0);
            require(torn_metadata && recovered == -EUCLEAN && disk.events.size() == recovery_events &&
                    disk.current == disk.durable, "unverifiable torn metadata rejected before any recovery writes");
            // Read inode checksums/attributes using immutable, independently
            // mounted fixture geometry. This is offline inspection, not a claim
            // that the torn primary superblock can be mounted or repaired.
            BatchDevice inspection(original);
            Volume geometry;
            require(geometry.mount(batch_read, &inspection, original.size()) == 0, "trusted inspection geometry");
            inspection.current = disk.durable;
            for (Size i = 0; i < changes.size(); ++i)
            {
                Inode inode;
                require(geometry.read_inode(changes[i].inode, inode) == 0 &&
                        (acknowledged ? new_attributes(inode, changes[i].update) : same_attributes(inode, before[i])),
                        "safe refusal preserves the acknowledged or uncommitted home inode state");
            }
            std::cout << "REFUSED " << recovered << '\n';
            return 0;
        }
        bool changed = check_atomic(*session, changes, before);
        require(!acknowledged || changed, "acknowledged attributes survived crash");
        require(session->close() == 0, "recovered close");
        save_sparse(std::string(argv[2]) + ".native.img", disk.durable);
        std::cout << "STATE " << (changed ? "new" : "old") << '\n';
        return 0;
    }
    require(error == 0, "normal attribute batch and close");
    print_performance(mode.c_str(), observed, elapsed);
    if (mode != "unprofiled")
    {
        unsigned commits = mode == "serial" ? count : (count + capacity - 1) / capacity;
        require(observed.transactions_committed == commits && observed.commit.calls == commits &&
                observed.validation.calls == commits && observed.layout_validation.calls == commits &&
                observed.attributes_committed == count &&
                observed.attribute_requests == count && observed.capacity_committed == uint64_t(commits) * capacity,
                "exact commit, validation, attribute and checkpoint barrier counters");
        // The final journal clear belongs to close, outside the measured loop.
        require(performance.flush.calls == observed.flush.calls + 1, "close flushes the deferred journal clear");
        require(observed.attributes.nanoseconds && observed.validation.nanoseconds && observed.flush.nanoseconds &&
                observed.backend_read.nanoseconds && observed.cache_hits, "optional clock and cache counters");
        require(observed.log_data_bytes_succeeded == observed.blocks_committed * block_size &&
                observed.checkpoint_data_bytes_succeeded == observed.log_data_bytes_succeeded,
                "full data journal and checkpoint accounting");
        if (count == capacity) require(observed.peak_transaction_blocks == capacity, "full image-capacity batch");
    }
    if (mode == "trace")
        for (const auto &event : disk.events)
            std::cout << "EVENT " << event.kind << ' ' << event.offset << ' ' << event.bytes << '\n';
    save_sparse(argv[2], disk.durable);
    // Reading through a reopened session proves no stale home/cache state survives.
    session = std::make_unique<WriteSession>();
    require(session->open(batch_io(disk), *workspace) == 0 && check_atomic(*session, changes, before),
            "complete final state");
    for (unsigned i = 0; i < count; ++i)
        require(contents(*session, changes[i].inode) == "payload-" + filename(i * (count == 1024 ? 1 : 16)),
                "attribute updates preserve file data");
    if (mode == "bounds")
    {
        AttributeChange duplicate[3] = {};
        duplicate[0].inode = duplicate[1].inode = duplicate[2].inode = changes[0].inode;
        duplicate[0].update.mask = kAttributeMode; duplicate[0].update.mode = 06777;
        duplicate[1].update.mask = kAttributeUid; duplicate[1].update.uid = 123456;
        duplicate[2].update.mask = kAttributeMode; duplicate[2].update.mode = 06750;
        require(session->set_attributes_batch(duplicate, 3, timestamp) == 0, "ordered duplicate inode changes");
        Inode changed;
        require(session->view().read_inode(changes[0].inode, changed) == 0 && changed.uid == 123456 &&
                (changed.mode & 07777) == 06750, "ownership clears privilege bits before explicit final mode");
    }
    require(session->close() == 0, "final close");
    return 0;
}
