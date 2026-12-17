// SPDX-License-Identifier: Apache-2.0
// Maven keeps unlinked lock files open while Surefire writes its reports.
#define main namespace_original_main
#include "native_ext4_namespace_harness.cpp"
#undef main

static uint64_t write_with_orphans(const std::vector<uint8_t> &original, unsigned count,
                                   const std::string &output)
{
    Device device(original);
    Performance performance = {};
    auto session = std::make_unique<WriteSession>();
    auto workspace = std::make_unique<WriteWorkspace>();
    WriteDevice storage = io(device);
    storage.performance = &performance;
    require(session->open(storage, *workspace) == 0, "open scaling fixture");
    uint32_t report = find(*session, 2, "report").number;
    std::vector<uint32_t> held;
    for (unsigned index = 0; index < count; ++index)
    {
        char name[32];
        snprintf(name, sizeof(name), "lock-%03u", index);
        held.push_back(find(*session, 2, name).number);
        require(session->unlink(2, name, 2200000000ULL, true) == 0, "hold unlinked lock file");
    }
    performance = {};
    write_file(*session, report, "Surefire report after tests", 2200000001ULL);
    uint64_t reads = performance.cache_hits + performance.cache_misses + performance.cache_bypasses;
    require(performance.transactions_committed == 1, "measure one report transaction");
    require(contents(*session, report) == "Surefire report after tests", "report contents");
    for (uint32_t number : held)
    {
        Inode inode;
        require(session->view().read_inode(number, inode) == 0 && !inode.links, "held inode still readable");
    }
    // Check both ends and middle removal before reclaiming the remaining holds.
    for (unsigned index : {count / 2, count - 1, 0U})
        require(session->reclaim_orphan(held[index]) == 0, "reclaim chain member");
    for (uint32_t number : held) require(session->reclaim_orphan(number) == 0, "reclaim all holds");
    require(session->close() == 0, "close scaling fixture");
    fsck(output, device.durable);
    return reads;
}

int main(int argc, char **argv)
{
    require(argc == 3, "usage: orphan-scaling fixture output");
    std::ifstream input(argv[1], std::ios::binary);
    require(input.good(), "open fixture");
    std::vector<uint8_t> original((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    uint64_t small = write_with_orphans(original, 32, argv[2]);
    uint64_t large = write_with_orphans(original, 64, argv[2]);
    std::cout << "report-read-requests orphans=32:" << small << " orphans=64:" << large << std::endl;
    require(large <= small * 5 / 2, "report validation must scale linearly with held orphan count");
}
