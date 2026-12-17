// SPDX-License-Identifier: Apache-2.0
// Original global recovery-owner census test. Linux builds the input fixture.
#include <algorithm>
#define main namespace_fixture_main
#include "native_ext4_namespace_harness.cpp"
#undef main

static constexpr unsigned kFiles = 1100;

static std::string census_value(unsigned index, bool changed = false)
{
    std::string value(600, '\0');
    for (unsigned byte = 0; byte < value.size(); ++byte) value[byte] = char((byte * 37 + index) & 255);
    for (unsigned byte = 0; byte < 4; ++byte) value[byte] = char(index >> (8 * byte));
    if (changed) value[599] ^= 0x55;
    return value;
}

int main(int argc, char **argv)
{
    require(argc == 4, "input output cut|recover|reject");
    std::ifstream input(argv[1], std::ios::binary);
    std::vector<uint8_t> original((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    Device device(original);
    auto workspace = std::make_unique<WriteWorkspace>();
    auto session = std::make_unique<WriteSession>();
    std::string mode = argv[3];
    int opened = session->open(io(device), *workspace);
    if (mode == "reject")
    {
        // The journal's boolean validation adapter may expose EOPNOTSUPP;
        // the writer still latches the underlying EUCLEAN owner mismatch.
        require((opened == -EUCLEAN || opened == -EOPNOTSUPP) && session->failed() &&
                !device.writes && !device.calls && device.current == original,
                "global census rejects corrupt inactive EA in its second batch before any write or flush");
        std::cout << "inactive second-batch owner mismatch refused without writes\n";
        return 0;
    }
    require(opened == 0, "open Linux fixture or pending native journal");
    if (mode == "cut")
    {
        Inode first = find(*session, 2, "ea0000");
        require(first.xattr_block != 0, "fixture external EA storage");
        device.calls = device.writes = 0;
        device.short_offset = first.xattr_block * session->view().block_size();
        device.short_prefix = 100;
        std::string value = census_value(0, true);
        require(session->set_xattr(first.number, "user.big", value.data(), value.size(), 2, 1730000900) == -EIO &&
                session->failed() && device.short_seen, "cut EA checkpoint after durable commit");
        std::ofstream output(argv[2], std::ios::binary);
        output.write(reinterpret_cast<const char *>(device.durable.data()), device.durable.size());
        require(bool(output), "save pending checkpoint fixture");
        std::cout << "durable journal with torn external EA checkpoint saved\n";
        return 0;
    }
    require(mode == "recover", "known mode");
    std::vector<uint64_t> physical;
    for (unsigned index = 0; index < kFiles; ++index)
    {
        char name[24];
        std::snprintf(name, sizeof(name), "ea%04u", index);
        Inode file = find(*session, 2, name);
        require(file.xattr_block &&
                std::find(physical.begin(), physical.end(), file.xattr_block) == physical.end(),
                "1100 distinct external EA blocks span more than one census batch");
        physical.push_back(file.xattr_block);
        std::string value(600, '\0');
        Size bytes = 0;
        require(session->view().get_xattr(file.number, "user.big", value.data(), value.size(), bytes) == 0 &&
                bytes == value.size() && value == census_value(index, index == 0),
                "recovered mutation and every inactive EA value remain exact");
    }
    require(std::count_if(physical.begin(), physical.end(), [&](uint64_t block)
                         { return block < physical.back(); }) >= 1024,
            "unrelated last EA belongs to the second sorted census batch");
    require(session->close() == 0, "clean-close recovered fixture");
    std::ofstream output(argv[2], std::ios::binary);
    output.write(reinterpret_cast<const char *>(device.durable.data()), device.durable.size());
    require(bool(output), "save clean native recovery");
    std::cout << "1100 distinct EA blocks recovered and checked across two global batches\n";
}
