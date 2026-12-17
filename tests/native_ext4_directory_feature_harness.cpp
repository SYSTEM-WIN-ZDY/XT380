// SPDX-License-Identifier: Apache-2.0
// Reuse original public-Journal forgery helpers to test the production replay policy.
// Its unused original main relies on main's implicit return; renaming only
// that test entry point must not impose an unrelated return-type diagnostic.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"
#define main write_bounds_original_main
#include "ext4_write_bounds_harness.cpp"
#undef main
#pragma clang diagnostic pop

int main(int argc, char **argv)
{
    assert(argc == 2);
    Device fixture;
    std::ifstream input(argv[1], std::ios::binary);
    fixture.image.assign(std::istreambuf_iterator<char>(input), {});
    fixture.block_size = 1024U << le32(fixture.image.data() + 1024 + 24);
    xjext4::Volume volume = {};
    assert(volume.mount(read_device, &fixture, fixture.image.size()) == 0);
    xjext4::Inode journal_inode;
    assert(volume.read_inode(8, journal_inode) == 0);
    fixture.journal = inline_blocks(journal_inode, fixture.block_size);
    auto workspace = std::make_unique<xjext4::WriteWorkspace>();
    for (bool clearing : {false, true})
    {
        Device device = fixture;
        auto *super = device.image.data() + 1024;
        if (clearing)
        {
            put32(super + 0x60, le32(super + 0x60) | 0x4000U);
            put32(super + 0x3fc, crc(0xffffffffU, super, 0x3fc));
        }
        uint64_t physical = 1024 / fixture.block_size;
        std::vector<uint8_t> after(device.image.begin() + physical * fixture.block_size,
                                   device.image.begin() + (physical + 1) * fixture.block_size);
        uint8_t *replacement = after.data() + 1024 % fixture.block_size;
        uint32_t features = le32(replacement + 0x60) | 4U;
        put32(replacement + 0x60, clearing ? features & ~0x4000U : features | 0x4000U);
        put32(replacement + 0x3fc, crc(0xffffffffU, replacement, 0x3fc));
        // No directory after-image justifies this bit change. The external
        // Journal publishes a valid committed record; WriteSession must reject
        // it before replay writes or log erasure, retaining all evidence.
        forge_pending(device, physical, after);
        rejected_open(device, *workspace);
    }
    std::cout << "uncontrolled LARGEDIR enable/clear rejected before replay writes\n";
}
