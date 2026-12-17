// SPDX-License-Identifier: Apache-2.0
#include <installer/esp_verify.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

using namespace xjinstaller;

static std::vector<uint8_t> load(const char *name)
{
    std::ifstream file(name, std::ios::binary);
    assert(file);
    return {std::istreambuf_iterator<char>(file), {}};
}

static uint32_t le32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

static void put32(uint8_t *p, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(n >> (i * 8));
}

struct Reader
{
    std::vector<uint8_t> &image;
    uint64_t calls = 0, fail = uint64_t(-1);
    bool failed = false;
    static bool read(void *opaque, uint64_t offset, void *output, EspVerifySize bytes)
    {
        auto &self = *static_cast<Reader *>(opaque);
        assert(!self.failed && bytes == 512 && !(offset % 512));
        assert(offset <= self.image.size() && bytes <= self.image.size() - offset);
        if (self.calls++ == self.fail) { self.failed = true; return false; }
        memcpy(output, self.image.data() + offset, bytes);
        return true;
    }
};

struct Fixture
{
    std::vector<uint8_t> image, loader, kernel;
    XJ_ROOT_BINDING binding{};
    uint32_t reserved, fat_sectors, data_start, root, spc;

    Fixture(char **args) : image(load(args[2])), loader(load(args[3])), kernel(load(args[4]))
    {
        memcpy(binding.bytes, "XJROOT01", 8);
        put32(binding.bytes + 8, 1); put32(binding.bytes + 12, 96);
        for (unsigned i = 0; i < 64; ++i) binding.bytes[16 + i] = uint8_t(i + 1);
        put32(binding.bytes + 80, uint32_t(kernel.size()));
        put32(binding.bytes + 88, xj_root_binding_crc32c(kernel.data(), kernel.size()));
        put32(binding.bytes + 92, xj_root_binding_crc32c(binding.bytes, 92));
        reserved = image[14] | (uint32_t(image[15]) << 8);
        fat_sectors = le32(image.data() + 36); spc = image[13];
        data_start = reserved + 2 * fat_sectors; root = le32(image.data() + 44);
    }

    uint64_t cluster_offset(uint32_t cluster)
    {
        return uint64_t(data_start + (cluster - 2) * spc) * 512;
    }

    uint64_t entry(uint32_t dir, const char *name)
    {
        uint64_t base = cluster_offset(dir);
        for (unsigned at = 0; at < spc * 512; at += 32)
            if (!memcmp(image.data() + base + at, name, 11)) return base + at;
        assert(false); return 0;
    }

    uint32_t entry_cluster(uint64_t at)
    {
        return uint32_t(image[at + 20]) << 16 | uint32_t(image[at + 21]) << 24 |
               image[at + 26] | uint32_t(image[at + 27]) << 8;
    }

    uint64_t fat_offset(uint32_t cluster)
    {
        return uint64_t(reserved) * 512 + uint64_t(cluster) * 4;
    }

    int run(Reader &reader, EspVerifyWorkspace &work, EspPublication &publication)
    {
        EspReadDevice device{Reader::read, &reader, image.size()};
        EspExpectedFiles files{loader.data(), loader.size(), kernel.data(), kernel.size()};
        return esp_verify_prepare_publication(device, files, binding, work, publication);
    }
};

int main(int argc, char **argv)
{
    assert(argc == 6);
    Fixture f(argv);
    std::vector<uint8_t> bits(esp_verify_bitmap_bytes(f.image.size()));
    EspVerifyWorkspace work{}; work.cluster_bits = bits.data(); work.cluster_bits_bytes = bits.size();
    EspPublication publication{};
    Reader reader{f.image};
    assert(f.run(reader, work, publication) == 0 && publication.ready && work.complete);
    uint64_t reads = reader.calls;
    assert(publication.sector_offset >= uint64_t(f.data_start) * 512);
    assert(!memcmp(publication.sector, f.binding.bytes, 96));
    assert(!memcmp(publication.sector + 96, f.image.data() + publication.sector_offset + 96, 416));
    assert(f.run(reader, work, publication) < 0 && reader.calls == reads);
    if (!strcmp(argv[1], "publish"))
    {
        std::ofstream output(argv[5], std::ios::binary);
        output.write(reinterpret_cast<const char *>(&publication.sector_offset), 8);
        output.write(reinterpret_cast<const char *>(publication.sector), 512);
        assert(output);
    }
    else if (!strcmp(argv[1], "faults"))
    {
        for (uint64_t cut = 0; cut < reads; ++cut)
        {
            EspVerifyWorkspace cutwork{}; cutwork.cluster_bits = bits.data(); cutwork.cluster_bits_bytes = bits.size();
            EspPublication cutpublication{};
            Reader cutreader{f.image}; cutreader.fail = cut;
            assert(f.run(cutreader, cutwork, cutpublication) < 0 && !cutpublication.ready);
            assert(cutwork.io_failed && cutreader.calls == cut + 1);
            assert(f.run(cutreader, cutwork, cutpublication) < 0 && cutreader.calls == cut + 1);
        }
        EspReadDevice device{Reader::read, &reader, f.image.size()};
        EspExpectedFiles files{f.loader.data(), f.loader.size(), f.kernel.data(), f.kernel.size()};
        for (unsigned variant = 0; variant < 8; ++variant)
        {
            auto baddevice = device; auto badfiles = files;
            EspVerifyWorkspace bad{}; bad.cluster_bits = bits.data(); bad.cluster_bits_bytes = bits.size();
            EspPublication out{}; XJ_ROOT_BINDING binding = f.binding;
            if (variant == 0) baddevice.bytes = 0;
            if (variant == 1) baddevice.read = nullptr;
            if (variant == 2) badfiles.loader_bytes = 0;
            if (variant == 3) badfiles.kernel_bytes = uint64_t(-1);
            if (variant == 4) bad.cluster_bits_bytes = 1;
            if (variant == 5) bad.cluster_bits = f.kernel.data();
            if (variant == 6) binding.bytes[88] ^= 1;
            if (variant == 7)
            {
                memcpy(binding.bytes + 32, binding.bytes + 16, 16);
                put32(binding.bytes + 92, xj_root_binding_crc32c(binding.bytes, 92));
            }
            assert(esp_verify_prepare_publication(baddevice, badfiles, binding, bad, out) < 0);
            assert(reader.calls == reads);
        }
    }
    else if (!strcmp(argv[1], "corrupt"))
    {
        unsigned variants = 0;
        auto mutation = [&](uint64_t offset, uint32_t value, bool both_fats = false)
        {
            uint8_t before[4], other[4]; memcpy(before, f.image.data() + offset, 4);
            uint64_t mirror = offset + uint64_t(f.fat_sectors) * 512;
            if (both_fats) memcpy(other, f.image.data() + mirror, 4);
            put32(f.image.data() + offset, value);
            if (both_fats) put32(f.image.data() + mirror, value);
            EspVerifyWorkspace bad{}; bad.cluster_bits = bits.data(); bad.cluster_bits_bytes = bits.size();
            EspPublication out{}; Reader badreader{f.image};
            assert(f.run(badreader, bad, out) < 0 && !out.ready && !bad.io_failed);
            memcpy(f.image.data() + offset, before, 4);
            if (both_fats) memcpy(f.image.data() + mirror, other, 4);
            ++variants;
        };
        mutation(11, 0); mutation(32, uint32_t(f.image.size() / 512 + 1)); mutation(44, 0);
        mutation(40, 0x80); mutation(48, 0); mutation(6 * 512 + 80, 1); mutation(512, 0);
        mutation(512 + 488, 0); mutation(7 * 512 + 508, 0);
        mutation(512 + 32, 1); mutation(7 * 512 + 100, 1);
        mutation(f.fat_offset(0), 0x0ffffff0, true); mutation(f.fat_offset(1), 0x07ffffff, true);
        mutation(f.fat_offset(f.root), 0x0fffffff); // Mirrored copies differ.
        uint32_t system = f.entry_cluster(f.entry(f.root, "SYSTEM     "));
        uint64_t kernel_entry = f.entry(system, "KERNEL  KRL");
        uint32_t kernel = f.entry_cluster(kernel_entry);
        mutation(f.fat_offset(kernel), kernel, true);
        mutation(f.fat_offset(kernel), 0x0fffffff, true);
        mutation(kernel_entry + 28, uint32_t(f.kernel.size() - 1));
        mutation(f.cluster_offset(kernel) + 12, le32(f.image.data() + f.cluster_offset(kernel) + 12) ^ 1);
        uint32_t last = (le32(f.image.data() + 32) - f.data_start) / f.spc + 1;
        assert(le32(f.image.data() + f.fat_offset(last)) == 0);
        mutation(f.fat_offset(last), 0x0fffffff, true); // Unreachable allocation.
        uint64_t padding = f.fat_offset(last + 1);
        assert(padding + 4 <= uint64_t(f.reserved + f.fat_sectors) * 512);
        mutation(padding, 1, true); // Matching noncanonical FAT padding.
        mutation(uint64_t(f.reserved + f.fat_sectors) * 512 - 4, 1); // Trailing mirror difference.
        uint32_t efi = f.entry_cluster(f.entry(f.root, "EFI        "));
        uint64_t boot_entry = f.entry(efi, "BOOT       ");
        mutation(boot_entry + 8, le32(f.image.data() + boot_entry + 8) | 0x0f000000);
        printf("corruptions=%u ", variants);
    }
    else assert(false);
    printf("reads=%llu sector=%llu PASS\n", static_cast<unsigned long long>(reads),
           static_cast<unsigned long long>(publication.sector_offset));
    return 0;
}
