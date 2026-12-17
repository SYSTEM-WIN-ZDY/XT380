// SPDX-License-Identifier: Apache-2.0
// Durable unlink/replacement intents and live zero-link inodes on a memory device.
#define main namespace_original_main
#include "native_ext4_namespace_harness.cpp"
#undef main

static bool durable_write(void *context, uint64_t offset, const void *data, Size bytes)
{
    bool done = write_device(context, offset, data, bytes);
    auto &device = *static_cast<Device *>(context);
    if (!done && device.failed_persists) memcpy(device.durable.data() + offset, data, bytes);
    return done;
}

static WriteDevice disk(Device &device)
{
    return {read_device, durable_write, flush_device, &device, device.current.size(), nullptr};
}

static uint16_t get16(const uint8_t *bytes) { return uint16_t(bytes[0]) | uint16_t(bytes[1]) << 8; }
static uint32_t get32(const uint8_t *bytes)
{
    return uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 | uint32_t(bytes[2]) << 16 | uint32_t(bytes[3]) << 24;
}

static std::vector<uint8_t> load(const char *path)
{
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "open fixture");
    return {(std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>()};
}

struct Baseline
{
    uint32_t victim, source, block;
    uint64_t free_blocks, free_inodes, victim_blocks;
};

static Baseline baseline(const std::vector<uint8_t> &original)
{
    Device device(original);
    Volume volume = {};
    require(volume.mount(read_device, &device, original.size()) == 0, "clean baseline reader");
    Inode root, victim, source;
    require(volume.read_inode(2, root) == 0 && volume.lookup(root, "target", victim) == 0 &&
            volume.lookup(root, "source", source) == 0, "baseline victim/source");
    return {victim.number, source.number, volume.block_size(), volume.free_blocks(), volume.free_inodes(),
            victim.blocks_512 * 512 / volume.block_size()};
}

static void check_sparse(const WriteSession &session, uint32_t number)
{
    Inode inode;
    require(session.view().read_inode(number, inode) == 0 && inode.size == 39 * session.view().block_size(),
            "old sparse victim size");
    std::vector<uint8_t> bytes(session.view().block_size());
    for (unsigned index = 0; index < 20; ++index)
    {
        Size completed = 0;
        require(session.view().read(inode, uint64_t(index * 2) * bytes.size(), bytes.data(), bytes.size(), completed) == 0 &&
                completed == bytes.size(), "old sparse victim read");
        for (uint8_t value : bytes) require(value == uint8_t(index * 2 * 13 + 97), "old sparse victim bytes");
    }
}

static int mutate(WriteSession &session, unsigned scenario, bool defer = false)
{
    return scenario ? session.rename(2, "source", 2, "target", 2200000000ULL, defer) :
                      session.unlink(2, "target", 2200000000ULL, defer);
}

static bool final_state(WriteSession &session, unsigned scenario, const Baseline &before, bool require_new = false)
{
    Inode target, victim;
    int lookup_error = lookup(session, 2, "target", target);
    bool changed = scenario ? !lookup_error && target.number == before.source : lookup_error == -ENOENT;
    if (changed)
    {
        require(session.view().read_inode(before.victim, victim) == -ENOENT, "deleted victim inode reclaimed");
        require(session.view().free_blocks() == before.free_blocks + before.victim_blocks &&
                session.view().free_inodes() == before.free_inodes + 1, "victim mapping/EA/inode counts reclaimed");
        if (scenario)
            require(missing(session, 2, "source") && contents(session, before.source) == "replacement source bytes",
                    "complete rename replacement namespace and source contents");
        else require(find(session, 2, "source").number == before.source, "unlink leaves source intact");
    }
    else
    {
        require(!require_new && !lookup_error && target.number == before.victim, "old or new namespace state");
        check_sparse(session, before.victim);
        require(find(session, 2, "source").number == before.source &&
                session.view().free_blocks() == before.free_blocks && session.view().free_inodes() == before.free_inodes,
                "old allocations intact");
    }
    return changed;
}

static uint64_t inode_table_offset(const Device &device, uint32_t number, uint32_t block)
{
    const uint8_t *super = device.current.data() + 1024;
    uint32_t inodes_per_group = get32(super + 0x28);
    uint32_t group = (number - 1) / inodes_per_group;
    uint32_t descriptor_size = (get32(super + 0x60) & 0x80U) ? get16(super + 0xfe) : 32;
    uint64_t gdt = uint64_t(block == 1024 ? 2 : 1) * block;
    const uint8_t *descriptor = device.current.data() + gdt + uint64_t(group) * descriptor_size;
    uint64_t table = get32(descriptor + 8);
    if (descriptor_size >= 64) table |= uint64_t(get32(descriptor + 0x28)) << 32;
    return (table + uint64_t((number - 1) % inodes_per_group) * get16(super + 0x58) / block) * block;
}

static std::string attribute(const WriteSession &session, uint32_t number)
{
    Size required = 0;
    require(session.view().get_xattr(number, "user.big", nullptr, 0, required) == 0, "held xattr size");
    std::string value(required, '\0');
    require(session.view().get_xattr(number, "user.big", value.data(), value.size(), required) == 0,
            "held xattr binary read");
    return value;
}

static void deferred(WriteSession &session, Device &device, const Baseline &before, unsigned scenario)
{
    uint32_t other = find(session, 2, "other").number;
    uint32_t third = find(session, 2, "third").number;
    uint32_t linked = find(session, 2, "linked").number;
    std::string original_xattr = attribute(session, before.victim);
    require(mutate(session, scenario, true) == 0 &&
            (scenario ? find(session, 2, "target").number == before.source : missing(session, 2, "target")),
            "defer last-link deletion or replacement");
    Inode held;
    require(session.view().read_inode(before.victim, held) == 0 && !held.links, "held zero-link inode readable");
    check_sparse(session, before.victim);
    size_t stopped = device.calls;
    require(session.close() == -EBUSY && device.calls == stopped && !session.failed(), "held close refuses without I/O");
    Inode created;
    const char *recreated_name = scenario ? "source" : "target";
    require(session.create(2, recreated_name, 0644, 1000, 1000, 2200000001ULL, created) == 0 &&
            created.number != before.victim && created.number != before.source,
            "same-name recreation never aliases held inode");
    write_file(session, before.victim, "live without name", 2200000002ULL);
    require(contents(session, created.number).empty(), "new inode unaffected by held-inode write");
    if (scenario)
        require(contents(session, find(session, 2, "target").number) == "replacement source bytes",
                "replacement name never aliases the held victim");
    AttributeUpdate update = {};
    update.mask = kAttributeMode | kAttributeUid;
    update.mode = 0600;
    update.uid = 70000;
    require(session.set_attributes(before.victim, update, 2200000003ULL) == 0, "held chmod/chown");
    std::string replacement(600, '\0');
    for (unsigned i = 0; i < replacement.size(); ++i) replacement[i] = char(i * 37 + 11);
    require(session.set_xattr(before.victim, "user.big", replacement.data(), replacement.size(), 2,
                              2200000004ULL) == 0 && attribute(session, before.victim) == replacement &&
            replacement != original_xattr, "held binary external-xattr replacement");
    require(session.truncate(before.victim, uint64_t(42) * before.block + 37, 2200000005ULL) == 0,
            "grow held orphan");
    const char tail[] = "held tail";
    Size done = 0;
    require(session.pwrite(before.victim, uint64_t(42) * before.block, tail, sizeof(tail), 2200000006ULL, done) == 0 &&
            done == sizeof(tail), "write grown held orphan");
    require(session.unlink(2, "other", 2200000007ULL, true) == 0 &&
            session.unlink(2, "third", 2200000008ULL, true) == 0, "multiple held orphan chain");
    require(session.reclaim_orphan(other) == 0 && session.reclaim_orphan(other) == 0 &&
            session.view().read_inode(other, held) == -ENOENT &&
            session.view().read_inode(third, held) == 0 && !held.links &&
            session.view().read_inode(before.victim, held) == 0 && !held.links,
            "middle orphan reclaim is idempotent and preserves other held members");
    require(session.truncate(linked, 777, 2200000009ULL) == 0, "linked truncate joins an existing held chain");
    require(session.view().read_inode(linked, held) == 0 && held.links == 1 && held.size == 777 &&
            find(session, 2, "linked").number == linked, "linked truncate completes without reclaiming held neighbors");
    require(session.truncate(before.victim, 777, 2200000010ULL) == 0 &&
            session.view().read_inode(before.victim, held) == 0 && !held.links && held.size == 777 &&
            attribute(session, before.victim) == replacement, "held shrink keeps payload and xattrs alive");
    require(contents(session, before.victim).substr(0, 17) == "live without name", "held shrunk data preserved");
    require(session.sync() == 0, "held state can sync");
    require(session.reclaim_orphan(before.victim) == 0 && session.reclaim_orphan(third) == 0 &&
            session.reclaim_orphan(before.victim) == 0 && session.reclaim_orphan(created.number) == 0,
            "last close reclaims last references and ordinary reclaim is no-op");
    require(session.view().read_inode(before.victim, held) == -ENOENT && missing(session, 2, "other") &&
            missing(session, 2, "third") && find(session, 2, recreated_name).number == created.number,
            "final held reclaim preserves recreated name");
    Inode directory, symbolic, slow_symbolic, unused;
    std::string slow_target(1000, 's');
    require(session.create(2, "held-dir", 0040755, 1000, 1000, 2200000011ULL, directory) == 0 &&
            session.symlink(2, "held-sym", "live symlink", 1000, 1000, 2200000012ULL, symbolic) == 0 &&
            session.symlink(2, "held-slow", slow_target.c_str(), 1000, 1000, 2200000012ULL, slow_symbolic) == 0 &&
            session.set_xattr(directory.number, "user.big", replacement.data(), replacement.size(), 0,
                              2200000012ULL) == 0 &&
            session.set_xattr(symbolic.number, "user.big", replacement.data(), replacement.size(), 0,
                              2200000012ULL) == 0 &&
            session.set_xattr(slow_symbolic.number, "user.big", replacement.data(), replacement.size(), 0,
                              2200000012ULL) == 0 &&
            session.unlink(2, "held-dir", 2200000013ULL, true) == 0 &&
            session.unlink(2, "held-sym", 2200000014ULL, true) == 0 &&
            session.unlink(2, "held-slow", 2200000014ULL, true) == 0,
            "hold an empty directory and fast/mapped symlinks with external attributes");
    require(session.view().read_inode(directory.number, held) == 0 && !held.links &&
            contents(session, symbolic.number) == "live symlink" && contents(session, slow_symbolic.number) == slow_target &&
            attribute(session, directory.number) == replacement && attribute(session, symbolic.number) == replacement &&
            attribute(session, slow_symbolic.number) == replacement, "held directory/symlinks and EAs remain readable");
    unsigned entries = 0;
    auto visit = [](void *context, const char *name, uint32_t, uint8_t) -> int
    {
        require(!strcmp(name, ".") || !strcmp(name, ".."), "held directory contains only dot entries");
        ++*static_cast<unsigned *>(context);
        return 0;
    };
    require(session.view().list_directory(held, visit, &entries) == 0 && entries == 2, "held directory can be listed");
    stopped = device.calls;
    require(session.close() == -EBUSY && device.calls == stopped, "directory/symlink holds block close without I/O");
    stopped = device.calls;
    require(session.create(directory.number, "forbidden", 0644, 1000, 1000, 2200000015ULL, unused) == -ENOENT &&
            device.calls == stopped && !session.failed(), "unlinked directory rejects new children without writes");
    require(session.reclaim_orphan(symbolic.number) == 0 && session.reclaim_orphan(slow_symbolic.number) == 0 &&
            session.reclaim_orphan(directory.number) == 0,
            "held symlink and directory final-close cleanup");
}

int main(int argc, char **argv)
{
    require(argc == 6, "mode scenario input output baseline");
    std::string mode = argv[1];
    unsigned scenario = unsigned(std::stoul(argv[2]));
    std::vector<uint8_t> original = load(argv[3]);
    Baseline before = baseline(load(argv[5]));
    auto workspace = std::make_unique<WriteWorkspace>();
    auto session = std::make_unique<WriteSession>();
    Device device(original);
    int error = session->open(disk(device), *workspace);
    if (mode == "reject")
    {
        require(error == -EUCLEAN || error == -EOPNOTSUPP || error == -ENOENT, "invalid orphan list rejected");
        require(device.calls == 0 && device.writes == 0, "invalid orphan performs no writes or flushes");
        return 0;
    }
    if (error) std::cerr << "initial open=" << error << '\n';
    require(error == 0, "orphan-delete fixture mount");
    if (mode == "deferred")
    {
        deferred(*session, device, before, scenario);
        require(session->close() == 0, "close after all held inodes reclaimed");
        fsck(argv[4], device.durable);
        return 0;
    }
    if (mode == "heldcuts")
    {
        Inode other = find(*session, 2, "other"), third = find(*session, 2, "third");
        uint64_t freed = before.victim_blocks + (other.blocks_512 + third.blocks_512) * 512 / before.block;
        auto hold_all = [&]()
        {
            require(session->unlink(2, "target", 2200000000ULL, true) == 0 &&
                    session->unlink(2, "other", 2200000001ULL, true) == 0 &&
                    session->unlink(2, "third", 2200000002ULL, true) == 0, "build three held orphan members");
        };
        auto cleaned = [&]()
        {
            Inode inode;
            require(session->view().read_inode(before.victim, inode) == -ENOENT &&
                    session->view().read_inode(other.number, inode) == -ENOENT &&
                    session->view().read_inode(third.number, inode) == -ENOENT &&
                    missing(*session, 2, "target") && missing(*session, 2, "other") && missing(*session, 2, "third") &&
                    session->view().free_blocks() == before.free_blocks + freed &&
                    session->view().free_inodes() == before.free_inodes + 3,
                    "restart reclaims every previously held orphan without leaks");
        };
        hold_all();
        device.calls = 0;
        require(session->reclaim_orphan(other.number) == 0, "reclaim held middle member");
        size_t calls = device.calls;
        require(session->close() == -EBUSY && session->reclaim_orphan(before.victim) == 0 &&
                session->reclaim_orphan(third.number) == 0, "finish normal held-chain cleanup");
        cleaned();
        require(session->close() == 0, "normal middle reclaim close");
        fsck(argv[4], device.durable);
        unsigned checked = 0;
        for (unsigned model = 0; model < 4; ++model) for (size_t cut = 0; cut < calls; ++cut)
        {
            device = Device(original);
            session = std::make_unique<WriteSession>();
            require(session->open(disk(device), *workspace) == 0, "held-chain cut fixture mount");
            hold_all();
            device.calls = 0;
            device.cut = cut;
            device.write_through = (model & 1U) != 0;
            device.failed_persists = (model & 2U) != 0;
            require(session->reclaim_orphan(other.number) == -EIO && session->failed(),
                    "held middle reclaim failure latches");
            device.current = device.durable;
            device.cut = std::numeric_limits<size_t>::max();
            device.write_through = device.failed_persists = false;
            session = std::make_unique<WriteSession>();
            error = session->open(disk(device), *workspace);
            if (error) std::cerr << "middle reclaim cut=" << cut << " model=" << model << " error=" << error << '\n';
            require(error == 0, "restart interrupted middle held-orphan reclaim");
            cleaned();
            require(session->close() == 0, "recovered middle reclaim close");
            fsck(argv[4], device.durable);
            ++checked;
        }
        std::cout << checked << " held middle-reclaim cut states\n";
        return 0;
    }
    if (mode == "recovercuts")
    {
        final_state(*session, scenario, before, true);
        size_t calls = device.calls;
        require(session->close() == 0, "normal orphan-delete recovery close");
        fsck(argv[4], device.durable);
        unsigned checked = 0;
        for (unsigned model = 0; model < 4; ++model) for (size_t cut = 0; cut < calls; ++cut)
        {
            device = Device(original);
            device.cut = cut;
            device.write_through = (model & 1U) != 0;
            device.failed_persists = (model & 2U) != 0;
            session = std::make_unique<WriteSession>();
            error = session->open(disk(device), *workspace);
            if (error != -EIO) std::cerr << "recovery cut=" << cut << " model=" << model << " error=" << error << '\n';
            require(error == -EIO && session->failed(), "recovery failure latches");
            device.current = device.durable;
            device.cut = std::numeric_limits<size_t>::max();
            device.failed_persists = device.write_through = false;
            session = std::make_unique<WriteSession>();
            error = session->open(disk(device), *workspace);
            if (error) std::cerr << "second recovery cut=" << cut << " model=" << model << " error=" << error << '\n';
            require(error == 0, "recovery itself remains restartable");
            final_state(*session, scenario, before, true);
            require(session->close() == 0, "restarted recovery close");
            fsck(argv[4], device.durable);
            ++checked;
        }
        std::cout << checked << " orphan-delete recovery cut states\n";
        return 0;
    }
    device.calls = 0;
    require(mutate(*session, scenario) == 0 && final_state(*session, scenario, before, true), "successful orphan delete");
    require(session->close() == 0, "successful delete close");
    size_t calls = device.calls;
    require(calls > 30, "20 allocation groups require bounded cleanup transactions");
    fsck(argv[4], device.durable);
    if (mode == "normal") return 0;
    if (mode == "pending")
    {
        device = Device(original);
        session = std::make_unique<WriteSession>();
        require(session->open(disk(device), *workspace) == 0, "pending delete mount");
        device.short_offset = inode_table_offset(device, before.victim, before.block);
        device.short_prefix = 0;
        require(mutate(*session, scenario) == -EIO && device.short_seen && session->failed(),
                "committed namespace intent interrupted before inode checkpoint");
        save_sparse(argv[4], device.durable);
        return 0;
    }
    require(mode == "cuts", "known test mode");
    unsigned checked = 0;
    for (unsigned model = 0; model < 4; ++model) for (size_t cut = 0; cut < calls; ++cut)
    {
        device = Device(original);
        session = std::make_unique<WriteSession>();
        require(session->open(disk(device), *workspace) == 0, "cut fixture mount");
        device.calls = 0;
        device.cut = cut;
        device.write_through = (model & 1U) != 0;
        device.failed_persists = (model & 2U) != 0;
        error = mutate(*session, scenario);
        if (!error) error = session->close();
        if (error != -EIO) std::cerr << "operation cut=" << cut << " model=" << model << " error=" << error << '\n';
        require(error == -EIO && session->failed(), "unlink/replacement failure latches");
        size_t stopped = device.calls;
        require(session->close() == -EIO && device.calls == stopped, "failed deletion stops I/O");
        device.current = device.durable;
        device.cut = std::numeric_limits<size_t>::max();
        device.write_through = device.failed_persists = false;
        session = std::make_unique<WriteSession>();
        error = session->open(disk(device), *workspace);
        if (error) std::cerr << "recover cut=" << cut << " model=" << model << " error=" << error << '\n';
        require(error == 0, "recover interrupted unlink/replacement");
        final_state(*session, scenario, before);
        require(session->close() == 0, "recovered deletion close");
        fsck(argv[4], device.durable);
        ++checked;
    }
    std::cout << checked << " unlink/replacement cut states\n";
}
