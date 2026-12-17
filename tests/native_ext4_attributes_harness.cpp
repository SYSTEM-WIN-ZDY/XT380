// SPDX-License-Identifier: Apache-2.0
// Reuse the independent memory device and Linux fsck runner from namespace tests.
#define main namespace_test_main
#include "native_ext4_namespace_harness.cpp"
#undef main

static std::string target(unsigned scenario, uint32_t block_size)
{
    return std::string(scenario == 2 ? 59 : scenario == 3 ? 60 : block_size - 1, 't');
}

static int apply(WriteSession &session, unsigned scenario)
{
    if (!scenario)
    {
        AttributeUpdate update = {};
        update.mask = kAttributeMode | kAttributeUid | kAttributeGid | kAttributeAtime | kAttributeMtime;
        update.mode = 0600;
        update.uid = 70000;
        update.gid = 80000;
        update.atime_seconds = -1;
        update.atime_nanoseconds = 999999999;
        update.mtime_seconds = 0x80000000LL;
        update.mtime_nanoseconds = 123456789;
        return session.set_attributes(find(session, 2, "source").number, update, 1730000900);
    }
    if (scenario == 1) return session.link(2, "hard-new", find(session, 2, "source").number, 1730000900);
    Inode created;
    return session.symlink(2, "sym-new", target(scenario, session.view().block_size()).c_str(),
                           70000, 80000, 1730000900, created);
}

static bool changed(WriteSession &session, unsigned scenario)
{
    Inode source = find(session, 2, "source");
    if (!scenario)
    {
        if ((source.mode & 07777) != 0600) return false;
        require(source.uid == 70000 && source.gid == 80000 && int64_t(source.atime) == -1 &&
                source.atime_nsec == 999999999 && source.mtime == 0x80000000ULL &&
                source.mtime_nsec == 123456789 && source.ctime == 1730000900, "complete metadata transaction");
        return true;
    }
    if (scenario == 1)
    {
        if (missing(session, 2, "hard-new")) { require(source.links == 1, "old link count"); return false; }
        Inode alias = find(session, 2, "hard-new");
        require(alias.number == source.number && alias.links == 2 && source.links == 2, "persisted hard link");
        return true;
    }
    if (missing(session, 2, "sym-new")) return false;
    Inode symlink = find(session, 2, "sym-new");
    require((symlink.mode & 0170000) == 0120000 && symlink.uid == 70000 && symlink.gid == 80000 &&
            contents(session, symlink.number) == target(scenario, session.view().block_size()),
            "complete fast or mapped symlink");
    return true;
}

int main(int argc, char **argv)
{
    require(argc == 5, "input output scenario normal|crash");
    std::ifstream input(argv[1], std::ios::binary);
    std::vector<uint8_t> original((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    unsigned scenario = unsigned(std::stoul(argv[3]));
    auto workspace = std::make_unique<WriteWorkspace>();
    Device device(original);
    auto session = std::make_unique<WriteSession>();
    require(session->open(io(device), *workspace) == 0, "attribute/link fixture mount");
    size_t before = device.calls;
    Inode refused;
    std::string too_long(session->view().block_size(), 'x');
    require(session->symlink(2, "too-long", too_long.c_str(), 0, 0, 1730000900, refused) == -ENAMETOOLONG &&
            device.calls == before, "overlong symlink rejected before writes");
    device.calls = 0;
    require(apply(*session, scenario) == 0 && changed(*session, scenario), "successful attribute/link mutation");
    require(session->close() == 0, "normal close");
    size_t calls = device.calls;
    fsck(argv[2], device.durable);
    if (std::string(argv[4]) == "normal") return 0;
    unsigned states = 0;
    for (bool through : {false, true}) for (bool persists : {false, true})
    {
        for (size_t cut = 0; cut < calls; ++cut)
        {
            device = Device(original);
            session = std::make_unique<WriteSession>();
            require(session->open(io(device), *workspace) == 0, "crash fixture mount");
            device.calls = 0;
            device.cut = cut;
            device.write_through = through;
            device.failed_persists = persists;
            int error = apply(*session, scenario);
            if (!error) error = session->close();
            require(error == -EIO && session->failed(), "injected I/O failure latches");
            size_t stopped = device.calls;
            require(session->close() == -EIO && device.calls == stopped, "failed session issues no new I/O");
            device.current = device.durable;
            device.cut = std::numeric_limits<size_t>::max();
            session = std::make_unique<WriteSession>();
            require(session->open(io(device), *workspace) == 0, "recover attribute/link transaction");
            changed(*session, scenario);
            require(contents(*session, find(*session, 2, "source").number) == "original source bytes",
                    "source contents unchanged");
            require(session->close() == 0, "recovered close");
            fsck(argv[2], device.durable);
            ++states;
        }
    }
    std::cout << states << " attribute/link crash states checked by Linux fsck\n";
    return 0;
}
