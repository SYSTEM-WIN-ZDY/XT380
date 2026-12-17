// SPDX-License-Identifier: Apache-2.0
// Reuse the independent fault media and Linux-compatible namespace observers.
#define main unused_attribute_batch_main
#include "native_ext4_attribute_batch_harness.cpp"
#undef main

namespace {

struct SmallFixture
{
    std::vector<std::string> names;
    std::vector<std::vector<uint8_t>> data;
    std::vector<SmallFileCreate> requests;
    std::vector<uint32_t> output;

    SmallFixture(WriteSession &session, unsigned count, unsigned bytes, bool variable = false)
        : names(count), data(count), requests(count), output(count, 0xdeadbeefU)
    {
        uint32_t parents[] = {find(session, 2, "parent-a").number, find(session, 2, "parent-b").number};
        const unsigned sizes[] = {0, 1, 4095, 4096, 4097, 16383, 16384, 37};
        for (unsigned i = 0; i < count; ++i)
        {
            char name[32]; snprintf(name, sizeof(name), "new-%03u", i); names[i] = name;
            data[i].resize(variable ? sizes[i % 8] : bytes);
            for (size_t j = 0; j < data[i].size(); ++j) data[i][j] = uint8_t(i * 71 + j * 113 + 23);
            requests[i] = {parents[i % 2], names[i].c_str(), data[i].data(), data[i].size()};
        }
    }
};

bool small_state(const Volume &volume, const SmallFixture &fixture)
{
    bool all_present = true, all_absent = true;
    for (size_t i = 0; i < fixture.requests.size(); ++i)
    {
        const auto &request = fixture.requests[i];
        Inode parent, inode;
        require(volume.read_inode(request.parent, parent) == 0, "parent checksum and geometry");
        int error = volume.lookup(parent, request.name, inode);
        require(!error || error == -ENOENT, "small file lookup");
        all_present &= !error; all_absent &= error == -ENOENT;
        if (error) continue;
        require(inode.mode == 0100600 && inode.uid == 0 && inode.gid == 0 && inode.links == 1 &&
                inode.size == request.bytes && inode.mtime == timestamp && inode.ctime == timestamp,
                "complete new inode metadata");
        std::vector<uint8_t> content(request.bytes);
        Size completed = 0;
        require(volume.read(inode, 0, content.data(), content.size(), completed) == 0 &&
                completed == content.size() && content == fixture.data[i], "exact new file bytes");
    }
    require(all_present || all_absent, "partial namespace/data batch became visible after recovery");
    return all_present;
}

void small_rejections(WriteSession &session, BatchDevice &disk, SmallFixture &fixture)
{
    auto original = disk.current;
    size_t calls = disk.events.size();
    require(session.create_small_files(nullptr, 0, UINT64_MAX, nullptr) == 0, "empty small batch");
    require(session.create_small_files(nullptr, 1, timestamp, fixture.output.data()) == -EINVAL, "null requests");
    require(session.create_small_files(fixture.requests.data(), 1, timestamp, nullptr) == -EINVAL, "null outputs");
    auto invalid = fixture.requests;
    invalid.back().name = "existing";
    invalid.back().parent = find(session, 2, "parent-a").number;
    require(session.create_small_files(invalid.data(), unsigned(invalid.size()), timestamp, fixture.output.data()) ==
            -EEXIST, "last name collision discards prior allocations");
    invalid = fixture.requests; invalid.back().name = invalid.front().name; invalid.back().parent = invalid.front().parent;
    require(session.create_small_files(invalid.data(), unsigned(invalid.size()), timestamp, fixture.output.data()) ==
            -EEXIST, "in-batch names read the transaction overlay");
    invalid = fixture.requests; invalid.back().bytes = SmallFileCreate::kMaximumBytes + 1;
    require(session.create_small_files(invalid.data(), unsigned(invalid.size()), timestamp, fixture.output.data()) ==
            -EFBIG, "bounded small file bytes");
    require(disk.current == original && disk.events.size() == calls && !session.failed(),
            "semantic errors do not write or poison the committed view");
    for (auto number : fixture.output) require(number == 0xdeadbeefU, "error never publishes inode numbers");
    require(!small_state(session.view(), fixture), "canceled names absent");
}

} // namespace

int main(int argc, char **argv)
{
    require(argc >= 4, "fixture output mode [cut model]");
    std::string mode = argv[3];
    auto original = load_image(argv[1]);
    BatchDevice disk(original);
    Performance performance{}; performance.now = monotonic;
    auto workspace = std::make_unique<WriteWorkspace>();
    auto session = std::make_unique<WriteSession>();
    require(session->open(batch_io(disk, &performance), *workspace, nullptr, nullptr, nullptr,
                          Journal::kExtendedUpdates) == 0, "small fixture mount");
    unsigned count = mode == "serial" || mode == "batched" ? 128 : mode == "capacity" ? 16 : 8;
    SmallFixture fixture(*session, count, mode == "capacity" ? 16384 : 1024, count == 8);
    if (mode == "inspect")
    {
        BatchDevice inspected(load_image(argv[2]));
        auto reader = std::make_unique<WriteSession>();
        auto read_workspace = std::make_unique<WriteWorkspace>();
        require(reader->open(batch_io(inspected), *read_workspace) == 0, "Linux-replayed small batch mount");
        std::cout << "STATE " << (small_state(reader->view(), fixture) ? "new" : "old") << '\n';
        return 0;
    }
    if (mode == "bounds") small_rejections(*session, disk, fixture);
    if (mode == "capacity")
    {
        auto before = disk.current; size_t calls = disk.events.size();
        require(session->create_small_files(fixture.requests.data(), count, timestamp, fixture.output.data()) ==
                -E2BIG, "64 data blocks plus metadata exceed image capacity");
        require(!session->failed() && before == disk.current && disk.events.size() == calls &&
                !small_state(session->view(), fixture), "capacity cancellation leaks no blocks or names");
        for (auto number : fixture.output) require(number == 0xdeadbeefU, "capacity output unpublished");
    }
    performance = {}; performance.now = monotonic; disk.events.clear();
    if (mode == "cut") { require(argc == 6, "cut index model"); disk.cut = std::stoull(argv[4]);
                          disk.model = unsigned(std::stoul(argv[5])); }
    BatchBarriers barriers;
    uint64_t start = monotonic(nullptr);
    int error = 0;
    if (mode == "serial")
    {
        for (unsigned i = 0; i < count && !error; ++i)
        {
            Inode created;
            error = session->create(fixture.requests[i].parent, fixture.requests[i].name,
                                     0100600, 0, 0, timestamp, created);
            if (!error)
            {
                barriers.check(performance, disk);
                Size completed;
                error = session->pwrite(created.number, 0, fixture.data[i].data(), fixture.data[i].size(),
                                         timestamp, completed);
                if (!error) barriers.check(performance, disk);
                require(error || completed == fixture.data[i].size(), "serial complete bytes");
                fixture.output[i] = created.number;
            }
        }
    }
    else
    {
        unsigned limit = mode == "capacity" ? 8 : SmallFileCreate::kMaximumFiles;
        for (unsigned first = 0; first < count && !error; first += limit)
        {
            unsigned amount = count - first < limit ? count - first : limit;
            error = session->create_small_files(fixture.requests.data() + first, amount, timestamp,
                                                 fixture.output.data() + first);
            if (!error) barriers.check(performance, disk);
        }
    }
    Performance observed = performance;
    uint64_t elapsed = monotonic(nullptr) - start;
    bool acknowledged = !error;
    if (error)
        for (auto number : fixture.output) require(number == 0xdeadbeefU, "failed I/O does not publish outputs");
    if (!error) error = session->close();
    if (mode == "cut")
    {
        require(error == -EIO && session->failed() && disk.failed, "small batch fault latches");
        size_t stopped = disk.events.size();
        require(session->sync() == -EIO && session->close() == -EIO &&
                session->create_small_files(fixture.requests.data(), count, timestamp, fixture.output.data()) == -EIO &&
                disk.events.size() == stopped, "small batch fail-stop has no cleanup/retry I/O");
        save_sparse(std::string(argv[2]) + ".crash.img", disk.durable);
        disk.current = disk.durable; disk.failed = false; disk.cut = Size(-1);
        session = std::make_unique<WriteSession>(); size_t before_recovery = disk.events.size();
        int recovered = session->open(batch_io(disk), *workspace);
        if (recovered)
        {
            const auto &event = disk.events[std::stoull(argv[4])];
            require(disk.model >= 2 && event.kind == 'W' &&
                    (std::stoull(argv[4]) == 4 || event.offset == 0) && recovered == -EUCLEAN &&
                    disk.events.size() == before_recovery && disk.current == disk.durable,
                    "unverifiable torn journal/super metadata fails closed without writes");
            BatchDevice inspection(original); Volume geometry;
            require(geometry.mount(batch_read, &inspection, original.size()) == 0, "trusted old geometry");
            inspection.current = disk.durable;
            require(small_state(geometry, fixture) == acknowledged, "refusal preserves acknowledged home state");
            std::cout << "REFUSED " << recovered << '\n';
            return 0;
        }
        bool changed = small_state(session->view(), fixture);
        require(!acknowledged || changed, "acknowledged complete files survive power loss");
        require(session->close() == 0, "small recovered close");
        save_sparse(std::string(argv[2]) + ".native.img", disk.durable);
        std::cout << "STATE " << (changed ? "new" : "old") << '\n';
        return 0;
    }
    require(error == 0, "complete small file operation");
    if (mode == "trace")
        for (const auto &event : disk.events)
            std::cout << "EVENT " << event.kind << ' ' << event.offset << ' ' << event.bytes << '\n';
    print_performance(mode.c_str(), observed, elapsed);
    unsigned commits = mode == "serial" ? count * 2 : mode == "batched" ? 8 : mode == "capacity" ? 2 : 1;
    require(observed.transactions_committed == commits, "exact small batch commit count");
    require(performance.flush.calls == observed.flush.calls + 1, "close flushes the deferred journal clear");
    if (mode != "serial") require(observed.small_files_committed == count, "acknowledged file counts");
    save_sparse(argv[2], disk.durable);
    session = std::make_unique<WriteSession>();
    require(session->open(batch_io(disk), *workspace) == 0 && small_state(session->view(), fixture),
            "all files survive clean close and reopen");
    for (unsigned i = 0; i < count; ++i)
    {
        Inode parent, inode;
        require(session->view().read_inode(fixture.requests[i].parent, parent) == 0 &&
                session->view().lookup(parent, fixture.requests[i].name, inode) == 0 &&
                inode.number == fixture.output[i], "published inode identities");
    }
    require(session->close() == 0, "final small close");
}
