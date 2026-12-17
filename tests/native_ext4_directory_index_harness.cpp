// SPDX-License-Identifier: Apache-2.0
// Real WriteSession transactions over independent Linux indexed-directory fixtures.
#define main namespace_original_main
#include "native_ext4_namespace_harness.cpp"
#undef main

static bool stable_write(void *context, uint64_t offset, const void *bytes, Size length)
{
    bool result = write_device(context, offset, bytes, length);
    auto &device = *static_cast<Device *>(context);
    if (!result && device.failed_persists) memcpy(device.durable.data() + offset, bytes, length);
    return result;
}

static WriteDevice disk(Device &device)
{
    return {read_device, stable_write, flush_device, &device, device.current.size(), nullptr};
}

static std::vector<std::string> names(const char *path)
{
    std::ifstream input(path);
    require(input.good(), "open name manifest");
    std::vector<std::string> result;
    std::string name;
    while (std::getline(input, name)) result.push_back(name);
    require(result.size() > 1, "seed names and one new name");
    return result;
}

static unsigned depth(WriteSession &session, uint32_t number)
{
    Inode inode;
    require(session.view().read_inode(number, inode) == 0 && (inode.flags & 0x1000U), "indexed inode flag");
    uint8_t block[4096];
    Size completed = 0;
    require(session.view().read(inode, 0, block, session.view().block_size(), completed) == 0 &&
            completed == session.view().block_size(), "read indexed root");
    return block[30];
}

static uint64_t inode_table_offset(const Device &device, uint32_t number, uint32_t block)
{
    auto u16 = [](const uint8_t *p) { return uint16_t(p[0]) | uint16_t(p[1]) << 8; };
    auto u32 = [](const uint8_t *p)
    { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; };
    const uint8_t *super = device.current.data() + 1024;
    uint32_t per_group = u32(super + 40), group = (number - 1) / per_group;
    uint32_t descriptor_size = (u32(super + 0x60) & 0x80U) ? u16(super + 254) : 32;
    const uint8_t *descriptor = device.current.data() + uint64_t(block == 1024 ? 2 : 1) * block +
                                uint64_t(group) * descriptor_size;
    uint64_t table = u32(descriptor + 8);
    if (descriptor_size >= 64) table |= uint64_t(u32(descriptor + 0x28)) << 32;
    return (table + uint64_t((number - 1) % per_group) * u16(super + 88) / block) * block;
}

static bool complete(WriteSession &session, const std::vector<std::string> &manifest, unsigned expected_depth,
                     bool require_new = false)
{
    Inode directory = find(session, 2, "indexed");
    for (size_t index = 0; index + 1 < manifest.size(); ++index)
    {
        Inode file = find(session, directory.number, manifest[index].c_str());
        require(contents(session, file.number) == "indexed seed bytes", "existing indexed file retained");
    }
    Inode created;
    int error = lookup(session, directory.number, manifest.back().c_str(), created);
    require(!error || (error == -ENOENT && !require_new), "atomic old or new indexed insertion");
    if (!error)
    {
        require(created.size == 0 && created.links == 1 && depth(session, directory.number) == expected_depth,
                "complete indexed structural split");
        return true;
    }
    return false;
}

static int insert(WriteSession &session, const std::vector<std::string> &manifest)
{
    Inode created;
    return session.create(find(session, 2, "indexed").number, manifest.back().c_str(), 0600, 70000, 80000,
                          2200000900ULL, created);
}

static void normal_operations(WriteSession &session)
{
    Inode directory = find(session, 2, "indexed"), second = find(session, 2, "second"), created, child;
    require(directory.flags & 0x1000U, "Linux built an indexed directory");
    uint16_t original_links = directory.links, second_links = second.links;
    require(session.create(directory.number, "native-created", 0644, 1000, 1000, 2200000900ULL, created) == 0,
            "create in imported indexed directory");
    write_file(session, created.number, "native indexed payload", 2200000901ULL);
    require(session.link(directory.number, "native-hard", created.number, 2200000902ULL) == 0 &&
            find(session, directory.number, "native-hard").links == 2, "indexed hard link");
    require(session.rename(directory.number, "native-created", second.number, "moved", 2200000903ULL) == 0 &&
            find(session, second.number, "moved").number == created.number, "indexed-to-linear rename");
    require(session.rename(second.number, "moved", directory.number, "native-renamed", 2200000904ULL) == 0,
            "linear-to-indexed rename");
    require(session.create(directory.number, "native-dir", 0040755, 1000, 1000, 2200000905ULL, child) == 0 &&
            find(session, 2, "indexed").links == original_links + 1, "indexed mkdir link count");
    require(session.rename(directory.number, "native-dir", second.number, "moved-dir", 2200000906ULL) == 0 &&
            find(session, 2, "indexed").links == original_links && find(session, 2, "second").links == second_links + 1,
            "indexed directory movement and parent links");
    require(session.unlink(second.number, "moved-dir", 2200000907ULL) == 0 &&
            find(session, 2, "second").links == second_links, "rmdir restores parent links");
    require(session.unlink(directory.number, "f0000", 2200000908ULL) == 0 &&
            missing(session, directory.number, "f0000"), "delete Linux indexed entry");
    Inode symbolic;
    require(session.symlink(directory.number, "native-sym", "native-renamed", 1000, 1000, 2200000909ULL, symbolic) == 0 &&
            contents(session, symbolic.number) == "native-renamed", "indexed symlink");
    require(contents(session, find(session, directory.number, "native-renamed").number) == "native indexed payload",
            "indexed alias payload preserved");
    require(session.unlink(directory.number, "native-hard", 2200000910ULL) == 0 &&
            find(session, directory.number, "native-renamed").links == 1, "indexed alias removal");
}

int main(int argc, char **argv)
{
    require(argc == 7, "mode input output names expected_depth new_blocks");
    std::string mode = argv[1];
    std::ifstream input(argv[2], std::ios::binary);
    std::vector<uint8_t> original((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    auto manifest = names(argv[4]);
    unsigned expected_depth = unsigned(std::stoul(argv[5])), appended = unsigned(std::stoul(argv[6]));
    auto workspace = std::make_unique<WriteWorkspace>();
    auto session = std::make_unique<WriteSession>();
    Device device(original);
    int error = session->open(disk(device), *workspace);
    if (mode == "mountreject")
    {
        require(error == -EUCLEAN || error == -EOPNOTSUPP, "malformed indexed filesystem rejected at mount");
        require(!device.calls && !device.writes, "mount rejection performs no writes or flushes");
        return 0;
    }
    if (error) std::cerr << "indexed fixture open=" << error << '\n';
    require(!error, "indexed fixture mount");
    if (mode == "normal")
    {
        normal_operations(*session);
        require(session->close() == 0, "normal indexed close");
        fsck(argv[3], device.durable);
        return 0;
    }
    device.calls = device.writes = 0;
    if (mode == "reject")
    {
        error = insert(*session, manifest);
        if (error != -EUCLEAN && error != -EOPNOTSUPP) std::cerr << "indexed reject error=" << error << '\n';
        require(error == -EUCLEAN || error == -EOPNOTSUPP, "invalid index rejected");
        require(!device.calls && !device.writes, "invalid index performs no writes or flushes");
        return 0;
    }
    Inode before = find(*session, 2, "indexed");
    error = insert(*session, manifest);
    if (error) std::cerr << "indexed insert=" << error << '\n';
    require(!error && complete(*session, manifest, expected_depth, true), "indexed split insertion");
    Inode after = find(*session, 2, "indexed");
    require(after.size == before.size + uint64_t(appended) * session->view().block_size(),
            "expected bounded structural allocations");
    if (mode == "collision")
    {
        uint8_t root[4096];
        Size completed = 0;
        require(session->view().read(after, 0, root, session->view().block_size(), completed) == 0 &&
                root[34] == 2 && root[35] == 0 && (root[40] & 1U), "equal-major split sets continuation bit");
        require(session->unlink(after.number, manifest[1].c_str(), 2200000901ULL) == 0 &&
                find(*session, after.number, manifest.back().c_str()).links == 1,
                "collision continuation survives deletion of its peer");
    }
    require(session->close() == 0, "successful indexed split close");
    size_t calls = device.calls;
    fsck(argv[3], device.durable);
    if (mode == "split" || mode == "collision") return 0;
    if (mode == "torn")
    {
        for (bool through : {false, true}) for (bool superblock : {false, true})
        {
            device = Device(original);
            session = std::make_unique<WriteSession>();
            require(session->open(disk(device), *workspace) == 0, "torn structural fixture mount");
            Inode directory = find(*session, 2, "indexed");
            uint32_t block = session->view().block_size();
            device.write_through = through;
            if (superblock)
            {
                device.short_offset = uint64_t(1024 / block) * block;
                device.short_prefix = 1024 % block + 0x62;
            }
            else
            {
                device.short_offset = inode_table_offset(device, directory.number, block);
                const uint8_t *super = device.current.data() + 1024;
                uint32_t per_group = uint32_t(super[40]) | uint32_t(super[41]) << 8 |
                                     uint32_t(super[42]) << 16 | uint32_t(super[43]) << 24;
                uint32_t inode_size = uint32_t(super[88]) | uint32_t(super[89]) << 8;
                device.short_prefix = uint64_t((directory.number - 1) % per_group) * inode_size % block + 0x70;
            }
            require(insert(*session, manifest) == -EIO && session->failed() && device.short_seen,
                    "tear superblock feature byte or inode size/mapping before its checksum");
            device.current = device.durable;
            device.short_offset = std::numeric_limits<uint64_t>::max();
            device.write_through = false;
            session = std::make_unique<WriteSession>();
            require(session->open(disk(device), *workspace) == 0 && complete(*session, manifest, expected_depth, true),
                    "repair torn structural checkpoint from strict complete after-state");
            require(session->close() == 0, "torn structural recovery close");
            fsck(argv[3], device.durable);
        }
        return 0;
    }
    if (mode == "pending")
    {
        device = Device(original);
        session = std::make_unique<WriteSession>();
        require(session->open(disk(device), *workspace) == 0, "pending indexed fixture mount");
        Inode directory = find(*session, 2, "indexed");
        device.short_offset = inode_table_offset(device, directory.number, session->view().block_size());
        device.short_prefix = 0;
        require(insert(*session, manifest) == -EIO && device.short_seen && session->failed(),
                "interrupt committed structural split before inode home checkpoint");
        save_sparse(argv[3], device.durable);
        return 0;
    }
    require(mode == "cuts", "known indexed-directory test mode");
    unsigned checked = 0;
    for (unsigned model = 0; model < 4; ++model) for (size_t cut = 0; cut < calls; ++cut)
    {
        device = Device(original);
        session = std::make_unique<WriteSession>();
        require(session->open(disk(device), *workspace) == 0, "indexed cut fixture mount");
        device.calls = 0;
        device.cut = cut;
        device.write_through = (model & 1U) != 0;
        device.failed_persists = (model & 2U) != 0;
        error = insert(*session, manifest);
        if (!error) error = session->close();
        if (error != -EIO) std::cerr << "index cut=" << cut << " model=" << model << " error=" << error << '\n';
        require(error == -EIO && session->failed(), "indexed split I/O failure latches");
        device.current = device.durable;
        device.cut = std::numeric_limits<size_t>::max();
        device.write_through = device.failed_persists = false;
        session = std::make_unique<WriteSession>();
        error = session->open(disk(device), *workspace);
        if (error) std::cerr << "index recover cut=" << cut << " model=" << model << " error=" << error << '\n';
        require(!error, "recover interrupted indexed split");
        complete(*session, manifest, expected_depth);
        require(session->close() == 0, "recovered indexed split close");
        fsck(argv[3], device.durable);
        ++checked;
    }
    std::cout << checked << " indexed split cut states\n";
}
