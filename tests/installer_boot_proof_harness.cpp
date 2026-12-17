// SPDX-License-Identifier: Apache-2.0
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <tuple>
#include <vector>
#include "installer/boot_proof.h"

static constexpr uint64_t page = 4096;
static constexpr uint64_t present = 1, user = 4, huge = 128, nx = 1ULL << 63;
static constexpr uint64_t address_mask = 0x000ffffffffff000ULL;
static unsigned checks;
static void expect_condition(bool condition, unsigned line)
{
    if (!condition) fprintf(stderr, "boot proof assertion failed at line %u after %u checks\n", line, checks);
    assert(condition);
    ++checks;
}
#define expect(condition) expect_condition((condition), __LINE__)

struct Tables
{
    std::map<uint64_t, std::array<uint64_t, 512>> storage;
    uint64_t root;
    uint64_t next = 0x10000;
    unsigned reads = 0;
    uint64_t                                      highest_read = 0;
    uint64_t fault_table = 0;
    unsigned fault_index = 0;

    Tables() { root = allocate(); }

    uint64_t allocate()
    {
        uint64_t physical = next;
        next += page;
        storage[physical] = {};
        return physical;
    }

    static bool read(void *context, uint64_t physical, unsigned index, uint64_t *output)
    {
        auto &tables = *static_cast<Tables *>(context);
        ++tables.reads;
        if (physical > tables.highest_read) tables.highest_read = physical;
        if (physical == tables.fault_table && index == tables.fault_index) return false;
        auto found = tables.storage.find(physical);
        if (found == tables.storage.end() || index >= 512) return false;
        *output = found->second[index];
        return true;
    }

    installer::TableReader reader()
    {
        // This host models a 52-bit, NX-enabled CPU with 1GiB-page support.
        // It deliberately makes no claim about the actual host or target CPU.
        installer::TableReader value{this, read, 52, true, true};
        return value;
    }

    uint64_t &entry(uint64_t address, unsigned at_level)
    {
        uint64_t physical = root;
        for (unsigned level = 4; level > at_level; --level)
        {
            unsigned index = unsigned((address >> (12 + 9 * (level - 1))) & 511);
            physical = storage.at(physical)[index] & address_mask;
        }
        return storage.at(physical)[unsigned((address >> (12 + 9 * (at_level - 1))) & 511)];
    }

    void map(uint64_t address, uint64_t physical, unsigned leaf_level = 1,
             unsigned user_levels = 0, bool pat = false)
    {
        uint64_t table = root;
        for (unsigned level = 4; level >= leaf_level; --level)
        {
            unsigned shift = 12 + 9 * (level - 1);
            unsigned index = unsigned((address >> shift) & 511);
            uint64_t flags = present | ((user_levels & (1U << level)) ? user : 0);
            if (level == leaf_level)
            {
                storage[table][index] = physical | flags | (level > 1 ? huge : 0) |
                                        (pat ? (level > 1 ? 1ULL << 12 : huge) : 0);
                return;
            }
            uint64_t child = storage[table][index] & address_mask;
            if (!child)
            {
                child = allocate();
                storage[table][index] = child | flags;
            }
            table = child;
        }
        assert(false);
    }

    void map_direct(uint64_t physical, uint64_t bytes)
    {
        for (uint64_t offset = 0; offset < bytes; offset += page)
            map(installer::direct_map_base + physical + offset, physical + offset);
    }
};

struct Map
{
    uint64_t stride;
    std::vector<uint8_t> storage;
    using Region = std::tuple<uint32_t, uint64_t, uint64_t>;

    Map(std::vector<Region> regions, uint64_t descriptor_bytes) : stride(descriptor_bytes)
    {
        // Every fixture retains the known bootstrap image independently of the
        // package/map regions being varied by the test.
        regions.emplace_back(1, 0x90000, 2);
        storage.resize(3 + regions.size() * stride, 0xCC);
        for (size_t index = 0; index < regions.size(); ++index)
        {
            auto [type, physical, pages] = regions[index];
            uint8_t *record = storage.data() + 3 + index * stride;
            uint64_t zero = 0;
            memcpy(record, &type, 4);
            memcpy(record + 8, &physical, 8);
            memcpy(record + 16, &zero, 8);
            memcpy(record + 24, &pages, 8);
            memcpy(record + 32, &zero, 8);
        }
    }

    boot_memory::MapView view() const
    {
        return {storage.data() + 3, storage.size() - 3, storage.size() - 3, stride};
    }
};

static XJ_INSTALLER_HANDOFF valid_handoff()
{
    XJ_INSTALLER_HANDOFF handoff = {};
    handoff.magic = XJ_INSTALLER_HANDOFF_MAGIC;
    handoff.version = XJ_INSTALLER_HANDOFF_VERSION;
    handoff.bytes = sizeof(handoff);
    handoff.root_format = XJ_INSTALLER_FORMAT_PAK1;
    handoff.system_profile = XJ_INSTALLER_PROFILE_EXT4_PAK2;
    handoff.root = {0x200000, page + 7, 2};
    handoff.system = {0x400000, page + 19, 2};
    handoff.loader_image_physical = 0x90003;
    handoff.loader_image_bytes = page + 1;
    // Source identity is outside this pure memory proof; unsupported transport
    // stays a valid handoff but the later source-selection gate must reject it.
    handoff.source.status = XJ_INSTALLER_SOURCE_UNSUPPORTED;
    return handoff;
}

static Map valid_map(uint64_t stride)
{
    return Map({{2, 0x400000, 2}, {2, 0x80000, 1}, {7, 0x100000, 32}, {2, 0x200000, 2}}, stride);
}

static void expect_no_mapping(Tables &tables, uint64_t address, uint64_t root = 0)
{
    installer::Mapping mapping = {1, 1, true};
    expect(!installer::resolve_mapping(tables.reader(), root ? root : tables.root, address, &mapping));
    expect(!mapping.physical && !mapping.remaining && !mapping.supervisor);
}

static void test_leaf_sizes_and_boundaries()
{
    for (unsigned level : {1, 2, 3})
    {
        uint64_t size = 1ULL << (12 + 9 * (level - 1));
        uint64_t physical = level == 3 ? 0x80000000 : 0x800000;
        for (bool pat : {false, true})
        {
            Tables tables;
            uint64_t address = installer::direct_map_base + physical;
            tables.map(address, physical, level, 0, pat);
            tables.map(address + size, physical + size, level, 0, pat);
            installer::Mapping mapping = {};
            expect(installer::resolve_mapping(tables.reader(), tables.root, address + size - 17, &mapping));
            expect(mapping.physical == physical + size - 17 && mapping.remaining == 17 && mapping.supervisor);
            tables.reads = 0;
            expect(installer::verify_direct_span(tables.reader(), tables.root, physical + size - 17, 34));
            expect(tables.reads == 2 * (5 - level));
            expect(installer::verify_direct_span(tables.reader(), tables.root, physical, size * 2));
            tables.entry(address + size, level) = 0;
            expect(!installer::verify_direct_span(tables.reader(), tables.root, physical + size - 17, 34));
            expect_no_mapping(tables, address + size);
        }
        if (level > 1)
        {
            for (unsigned reserved : {13U, unsigned(12 + 9 * (level - 1) - 1)})
            {
                Tables tables;
                uint64_t address = installer::direct_map_base + physical;
                tables.map(address, physical, level);
                tables.entry(address, level) |= 1ULL << reserved;
                expect_no_mapping(tables, address);
                expect(!installer::verify_direct_span(tables.reader(), tables.root, physical, 1));
            }
        }
    }
    for (unsigned first_level : {2, 3})
    {
        uint64_t size = 1ULL << (12 + 9 * (first_level - 1));
        uint64_t physical = first_level == 3 ? 0x80000000 : 0x800000;
        Tables mixed;
        mixed.map(installer::direct_map_base + physical, physical, first_level);
        mixed.map(installer::direct_map_base + physical + size, physical + size, first_level - 1);
        expect(installer::verify_direct_span(mixed.reader(), mixed.root, physical + size - 1, page + 1));
    }
}

static void test_user_permissions()
{
    constexpr unsigned all_user = (1U << 4) | (1U << 3) | (1U << 2) | (1U << 1);
    for (unsigned leaf : {1, 2, 3})
    {
        uint64_t physical = leaf == 3 ? 0x80000000 : 0x800000;
        uint64_t address = installer::direct_map_base + physical;
        Tables user_tables;
        user_tables.map(address, physical, leaf, all_user);
        installer::Mapping mapping = {};
        expect(installer::resolve_mapping(user_tables.reader(), user_tables.root, address + 7, &mapping));
        expect(mapping.physical == physical + 7 && !mapping.supervisor);
        expect(!installer::verify_direct_span(user_tables.reader(), user_tables.root, physical, 1));
        for (unsigned supervisor_level = 4; supervisor_level >= leaf; --supervisor_level)
        {
            Tables tables;
            tables.map(address, physical, leaf, all_user & ~(1U << supervisor_level));
            expect(installer::resolve_mapping(tables.reader(), tables.root, address + 7, &mapping));
            expect(mapping.supervisor && mapping.physical == physical + 7);
            expect(installer::verify_direct_span(tables.reader(), tables.root, physical, 1));
        }
    }
}

static void test_bad_tables_and_addresses()
{
    uint64_t physical = 0x800000;
    uint64_t address = installer::direct_map_base + physical;
    for (unsigned level = 4; level > 0; --level)
    {
        Tables tables;
        tables.map(address, physical);
        tables.entry(address, level) &= ~present;
        expect_no_mapping(tables, address);
    }
    Tables tables;
    tables.map(address, physical);
    tables.entry(address, 4) |= huge;
    expect_no_mapping(tables, address);
    tables.entry(address, 4) &= ~huge;
    uint64_t leaf_table = tables.entry(address, 2) & address_mask;
    tables.fault_table = leaf_table;
    tables.fault_index = unsigned((address >> 12) & 511);
    expect_no_mapping(tables, address);
    tables.fault_table = 0;
    tables.entry(address, 1) += page;
    expect(!installer::verify_direct_span(tables.reader(), tables.root, physical, 1));
    tables.entry(address, 1) -= page;
    tables.entry(address, 3) = present;
    expect_no_mapping(tables, address);
    expect_no_mapping(tables, 1ULL << 47);
    expect_no_mapping(tables, installer::direct_map_base - 1);
    expect_no_mapping(tables, address, tables.root + 1);
    expect_no_mapping(tables, address, 1ULL << 52);
    installer::Mapping output = {1, 1, true};
    auto reader = tables.reader();
    reader.read_entry = nullptr;
    expect(!installer::resolve_mapping(reader, tables.root, address, &output) && !output.physical);
    expect(!installer::resolve_mapping(tables.reader(), 0, address, &output));
    expect(!installer::resolve_mapping(tables.reader(), tables.root, address, nullptr));
    expect(!installer::verify_direct_span(tables.reader(), tables.root, 0, 1));
    expect(!installer::verify_direct_span(tables.reader(), tables.root, physical, 0));
    expect(!installer::verify_direct_span(tables.reader(), tables.root, installer::direct_map_bytes, 1));
    expect(!installer::verify_direct_span(tables.reader(), tables.root, installer::direct_map_bytes - 1, 2));
    expect(!installer::verify_direct_span(tables.reader(), tables.root, __UINT64_MAX__ - 1, 3));
    Tables canonical;
    canonical.map(0x7FFFFFFFF000, physical);
    expect(installer::resolve_mapping(canonical.reader(), canonical.root, 0x7FFFFFFFFFFF, &output));
    expect(output.physical == physical + page - 1);
    canonical.map(0xFFFFFFFFFFFFF000, physical);
    expect(installer::resolve_mapping(canonical.reader(), canonical.root, __UINT64_MAX__, &output));
    expect(output.physical == physical + page - 1);
    uint64_t last_page = installer::direct_map_bytes - page;
    canonical.map(installer::direct_map_base + last_page, last_page);
    expect(installer::verify_direct_span(canonical.reader(), canonical.root, last_page, page));
}

static void test_hardware_profiles()
{
    uint64_t physical = 0x800000;
    uint64_t address = installer::direct_map_base + physical;
    Tables tables;
    tables.map(address, physical);
    installer::Mapping mapping = {};
    for (uint8_t bits : {0, 31, 53, 64})
    {
        auto reader = tables.reader();
        reader.physical_bits = bits;
        tables.reads = 0;
        expect(!installer::resolve_mapping(reader, tables.root, address, &mapping));
        expect(!mapping.physical && !mapping.remaining && !mapping.supervisor && !tables.reads);
    }
    auto reader = tables.reader();
    reader.physical_bits = 32;
    tables.reads = 0;
    expect(!installer::resolve_mapping(reader, tables.root | (1ULL << 40), address, &mapping));
    expect(!tables.reads);
    for (unsigned level = 4; level > 0; --level)
    {
        Tables high;
        high.map(address, physical);
        high.entry(address, level) |= 1ULL << 40;
        reader = high.reader();
        reader.physical_bits = 32;
        expect(!installer::resolve_mapping(reader, high.root, address, &mapping));
        expect(!mapping.physical && high.reads == 5 - level);
    }
    for (unsigned level = 4; level > 0; --level)
    {
        Tables execute_disable;
        execute_disable.map(address, physical);
        execute_disable.entry(address, level) |= nx;
        reader = execute_disable.reader();
        expect(installer::resolve_mapping(reader, execute_disable.root, address, &mapping));
        expect(mapping.physical == physical && mapping.supervisor);
        reader.nx_enabled = false;
        expect(!installer::resolve_mapping(reader, execute_disable.root, address, &mapping));
        expect(!mapping.physical && !mapping.remaining);
    }
    Tables gigabyte;
    gigabyte.map(installer::direct_map_base + 0x80000000, 0x80000000, 3, 0, true);
    reader = gigabyte.reader();
    expect(installer::resolve_mapping(reader, gigabyte.root, installer::direct_map_base + 0x80000007, &mapping));
    expect(mapping.physical == 0x80000007);
    reader.gigabyte_pages = false;
    expect(!installer::resolve_mapping(reader, gigabyte.root, installer::direct_map_base + 0x80000007, &mapping));
    expect(!mapping.physical && !mapping.remaining);
    Tables megabyte;
    megabyte.map(address, physical, 2, 0, true);
    reader = megabyte.reader();
    reader.gigabyte_pages = false;
    reader.nx_enabled = false;
    reader.physical_bits = 32;
    expect(installer::resolve_mapping(reader, megabyte.root, address + 19, &mapping));
    expect(mapping.physical == physical + 19 && mapping.supervisor);
}

static void expect_bad_proof(const XJ_INSTALLER_HANDOFF &handoff, const boot_memory::MapView &map,
                             Tables &tables, uint64_t map_physical = 0x80003, int error = -14)
{
    installer::BootPackageProof proof = {{1, 1}, {1, 1}, 1, true};
    installer::BootProofDiagnostic diagnostic = {};
    auto                           reader     = tables.reader();
    reader.diagnostic                         = &diagnostic;
    expect(installer::prove_boot_packages(handoff, map, map_physical, reader, tables.root, &proof) == error);
    expect(diagnostic.reason != nullptr);
    expect(!proof.valid && !proof.root.start && !proof.root.end && !proof.system.start && !proof.profile);
}

static void test_package_proofs()
{
    for (uint64_t stride : {48, 64})
    {
        auto handoff = valid_handoff();
        auto map = valid_map(stride);
        Tables tables;
        tables.map_direct(handoff.root.physical, handoff.root.pages * page);
        tables.map_direct(handoff.system.physical, handoff.system.pages * page);
        installer::BootPackageProof proof = {};
        expect(installer::prove_boot_packages(handoff, map.view(), 0x80003, tables.reader(), tables.root, &proof) == 0);
        expect(proof.valid && proof.root.start == 0x200000 && proof.root.end == 0x202000);
        expect(proof.system.start == 0x400000 && proof.system.end == 0x402000);
        expect(proof.profile == XJ_INSTALLER_PROFILE_EXT4_PAK2);
        expect(installer::packages_overlap(proof, 0x200001, 1));
        expect(installer::packages_overlap(proof, 0x1FFFFF, 2));
        expect(installer::packages_overlap(proof, 0x401FFF, 1));
        expect(!installer::packages_overlap(proof, 0x202000, 1));
        expect(!installer::packages_overlap(proof, 0x300000, 1));
        expect(!installer::packages_overlap(proof, 0x200000, 0));
        expect(installer::packages_overlap(proof, __UINT64_MAX__ - 1, 3));
        proof.valid = false;
        expect(!installer::packages_overlap(proof, 0x200000, 1));

        for (uint32_t type : {0U, 1U, 3U, 4U, 7U, 11U})
        {
            Map bad({{type, 0x200000, 2}, {2, 0x400000, 2}, {2, 0x80000, 1}}, stride);
            expect_bad_proof(handoff, bad.view(), tables);
        }
        Map hole({{2, 0x200000, 1}, {2, 0x400000, 2}, {2, 0x80000, 1}}, stride);
        expect_bad_proof(handoff, hole.view(), tables);
        Map system_hole({{2, 0x200000, 2}, {2, 0x400000, 1}, {2, 0x80000, 1}}, stride);
        expect_bad_proof(handoff, system_hole.view(), tables);
        Map system_conventional({{2, 0x200000, 2}, {7, 0x400000, 2}, {2, 0x80000, 1}}, stride);
        expect_bad_proof(handoff, system_conventional.view(), tables);
        Map system_mmio({{2, 0x200000, 2}, {11, 0x400000, 2}, {2, 0x80000, 1}}, stride);
        expect_bad_proof(handoff, system_mmio.view(), tables);
        Map adjacent({{2, 0x200000, 1}, {2, 0x201000, 1}, {2, 0x400000, 2}, {2, 0x80000, 1}}, stride);
        expect(installer::prove_boot_packages(handoff, adjacent.view(), 0x80003,
                                              tables.reader(), tables.root, &proof) == 0);
        Map duplicate({{2, 0x200000, 2}, {2, 0x200000, 1}, {2, 0x400000, 2}, {2, 0x80000, 1}}, stride);
        expect_bad_proof(handoff, duplicate.view(), tables);
        Map conventional_map({{2, 0x200000, 2}, {2, 0x400000, 2}, {7, 0x80000, 1}}, stride);
        expect_bad_proof(handoff, conventional_map.view(), tables);
        Map boot_services_map({{2, 0x200000, 2}, {2, 0x400000, 2}, {4, 0x80000, 1}}, stride);
        expect(installer::prove_boot_packages(handoff, boot_services_map.view(), 0x80003,
                                              tables.reader(), tables.root, &proof) == 0);
        expect_bad_proof(handoff, map.view(), tables, handoff.root.physical + 3);
        expect_bad_proof(handoff, map.view(), tables, handoff.system.physical + 3);
        expect_bad_proof(handoff, map.view(), tables, 0x70000);
        auto bad_loader = handoff;
        bad_loader.loader_image_physical = handoff.root.physical + 3;
        expect_bad_proof(bad_loader, map.view(), tables);
        bad_loader = handoff;
        bad_loader.loader_image_physical = handoff.system.physical + 3;
        expect_bad_proof(bad_loader, map.view(), tables);
        bad_loader = handoff;
        bad_loader.loader_image_physical = 0x100003; // ConventionalMemory, never boot-owned.
        expect_bad_proof(bad_loader, map.view(), tables);
        bad_loader = handoff;
        bad_loader.loader_image_physical = 0x70003; // Missing descriptor.
        expect_bad_proof(bad_loader, map.view(), tables);
        bad_loader = handoff;
        bad_loader.loader_image_physical = 0;
        expect_bad_proof(bad_loader, map.view(), tables, 0x80003, -22);
        bad_loader = handoff;
        bad_loader.loader_image_bytes = __UINT64_MAX__;
        expect_bad_proof(bad_loader, map.view(), tables, 0x80003, -22);
        auto malformed_map = map.view();
        --malformed_map.map_bytes;
        expect_bad_proof(handoff, malformed_map, tables);
        auto malformed_handoff = handoff;
        malformed_handoff.root.pages = 1;
        expect_bad_proof(malformed_handoff, map.view(), tables, 0x80003, -22);
        malformed_handoff = handoff;
        malformed_handoff.root.pages = 3;
        expect_bad_proof(malformed_handoff, map.view(), tables, 0x80003, -22);
        malformed_handoff = handoff;
        malformed_handoff.system.bytes = 0;
        expect_bad_proof(malformed_handoff, map.view(), tables, 0x80003, -22);
        malformed_handoff = handoff;
        malformed_handoff.reserved[0] = 1;
        expect_bad_proof(malformed_handoff, map.view(), tables, 0x80003, -22);
        malformed_handoff = handoff;
        malformed_handoff.reserved0 = 1;
        expect_bad_proof(malformed_handoff, map.view(), tables, 0x80003, -22);
        malformed_handoff = handoff;
        malformed_handoff.system_profile = 99;
        expect_bad_proof(malformed_handoff, map.view(), tables, 0x80003, -22);
        malformed_handoff = handoff;
        malformed_handoff.root_format = XJ_INSTALLER_FORMAT_PAK2;
        expect_bad_proof(malformed_handoff, map.view(), tables, 0x80003, -22);
        malformed_handoff = handoff;
        malformed_handoff.system.physical = handoff.root.physical + page;
        expect_bad_proof(malformed_handoff, map.view(), tables, 0x80003, -22);
        malformed_handoff = handoff;
        malformed_handoff.root.physical = __UINT64_MAX__ - page + 1;
        expect_bad_proof(malformed_handoff, map.view(), tables, 0x80003, -22);
        malformed_handoff = handoff;
        malformed_handoff.root.physical += 1;
        expect_bad_proof(malformed_handoff, map.view(), tables, 0x80003, -22);
        handoff.system_profile = XJ_INSTALLER_PROFILE_FAT32_PAK1;
        expect(installer::prove_boot_packages(handoff, map.view(), 0x80003,
                                              tables.reader(), tables.root, &proof) == 0);
        expect(proof.profile == XJ_INSTALLER_PROFILE_FAT32_PAK1);
        expect(installer::prove_boot_packages(handoff, map.view(), 0x80003,
                                              tables.reader(), tables.root, nullptr) == -22);
        Tables wrong_system = tables;
        wrong_system.entry(installer::direct_map_base + handoff.system.physical, 1) += page;
        expect_bad_proof(handoff, map.view(), wrong_system);
        Tables system_user = tables;
        uint64_t system_virtual = installer::direct_map_base + handoff.system.physical;
        for (unsigned level = 4; level > 0; --level) system_user.entry(system_virtual, level) |= user;
        expect_bad_proof(handoff, map.view(), system_user);
        Tables read_fault = tables;
        read_fault.fault_table = read_fault.entry(installer::direct_map_base + handoff.root.physical, 2) & address_mask;
        read_fault.fault_index = unsigned((handoff.root.physical >> 12) & 511);
        expect_bad_proof(handoff, map.view(), read_fault);
        tables.entry(installer::direct_map_base + handoff.root.physical + page, 1) = 0;
        expect_bad_proof(handoff, map.view(), tables);
    }
}

static void test_large_package_above_4g()
{
    // Large leaves let the real proof walk multi-GiB spans without allocating
    // package contents. Exercise the current image and both sides of 4 GiB.
    for (uint64_t bytes : {2385356109ULL, (4ULL << 30) - 1, 4ULL << 30})
    {
        auto handoff = valid_handoff();
        handoff.system = {6ULL << 30, bytes, (bytes + page - 1) / page};
        Map map({{2, handoff.root.physical, handoff.root.pages},
                 {2, handoff.system.physical, handoff.system.pages}, {2, 0x80000, 1}}, 48);
        Tables tables;
        tables.map_direct(handoff.root.physical, handoff.root.pages * page);
        for (uint64_t offset = 0; offset < handoff.system.pages * page; offset += 1ULL << 30)
            tables.map(installer::direct_map_base + handoff.system.physical + offset,
                       handoff.system.physical + offset, 3);
        installer::BootPackageProof proof = {};
        expect(installer::prove_boot_packages(handoff, map.view(), 0x80003,
                                              tables.reader(), tables.root, &proof) == 0);
        expect(proof.valid && proof.system.start == handoff.system.physical);
        expect(proof.system.end == handoff.system.physical + handoff.system.pages * page);
    }
    auto oversized = valid_handoff();
    oversized.system = {6ULL << 30, (4ULL << 30) + 1, ((4ULL << 30) / page) + 1};
    expect(!xj_installer_handoff_valid(&oversized));
}

static installer::TableWorkspace closure_workspace;

static void expect_bad_closure(Tables &tables, installer::TableReader reader)
{
    installer::BootProofDiagnostic diagnostic = {};
    reader.diagnostic                         = &diagnostic;
    closure_workspace.count = 42;
    closure_workspace.report                  = {7, 8, 9, 3, 64};
    expect(!installer::verify_table_closure(reader, tables.root, &closure_workspace));
    expect(closure_workspace.count == 0);
    expect(!closure_workspace.report.high_leaf_count && !closure_workspace.report.first_table &&
           !closure_workspace.report.first_entry && !closure_workspace.report.first_level &&
           !closure_workspace.report.first_index);
    expect(diagnostic.reason != nullptr);
}

struct ClosurePackageReader
{
    Tables *tables;
    installer::BootPackageProof proof;
    unsigned refused = 0;

    static bool read(void *opaque, uint64_t physical, unsigned index, uint64_t *output)
    {
        auto &context = *static_cast<ClosurePackageReader *>(opaque);
        if (installer::packages_overlap(context.proof, physical, page))
        {
            ++context.refused;
            return false;
        }
        return Tables::read(context.tables, physical, index, output);
    }

    installer::TableReader reader() { return {this, read, 52, true, true}; }
};

static void test_table_closure_sharing_and_package_alias()
{
    Tables empty;
    expect(installer::verify_table_closure(empty.reader(), empty.root, &closure_workspace));
    expect(closure_workspace.count == 1 && empty.reads == 512);
    empty.storage[empty.root][511] = __UINT64_MAX__ & ~present;
    auto absent_reader = empty.reader();
    absent_reader.physical_bits = 32;
    absent_reader.nx_enabled = false;
    absent_reader.gigabyte_pages = false;
    expect(installer::verify_table_closure(absent_reader, empty.root, &closure_workspace));
    expect(closure_workspace.count == 1);
    Tables shared;
    constexpr unsigned all_user = (1U << 4) | (1U << 3) | (1U << 2) | (1U << 1);
    shared.map(0x800000, 0x800000, 1, all_user);
    shared.storage[shared.root][256] = shared.storage[shared.root][0];
    expect(installer::verify_table_closure(shared.reader(), shared.root, &closure_workspace));
    expect(closure_workspace.count == 4 && shared.reads == 4 * 512);
    // Closure reserves the entire tree regardless of effective user access;
    // the separate direct-span proof must still refuse an all-user mapping.
    expect(!installer::verify_direct_span(shared.reader(), shared.root, 0x800000, 1));
    unsigned shared_leaf_count = 0;
    for (uint64_t index = 0; index < closure_workspace.count; ++index)
        if (closure_workspace.entries[index].level == 1) ++shared_leaf_count;
    expect(shared_leaf_count == 1);

    Tables tables;
    auto handoff = valid_handoff();
    tables.map_direct(handoff.root.physical, handoff.root.pages * page);
    tables.map_direct(handoff.system.physical, handoff.system.pages * page);
    ClosurePackageReader reader{&tables, {{handoff.root.physical, handoff.root.physical + handoff.root.pages * page},
                                        {handoff.system.physical,
                                         handoff.system.physical + handoff.system.pages * page},
                                        handoff.system_profile, true}};
    expect(installer::verify_direct_span(reader.reader(), tables.root, handoff.root.physical,
                                         handoff.root.pages * page));
    expect(installer::verify_direct_span(reader.reader(), tables.root, handoff.system.physical,
                                         handoff.system.pages * page));
    expect(reader.refused == 0);
    // This high-half child is not on any preceding address lookup path. The
    // closure must reach and reject it before reading its package bytes.
    tables.storage[tables.root][300] = handoff.root.physical | present;
    expect_bad_closure(tables, reader.reader());
    expect(reader.refused == 1);
    tables.storage[tables.root][300] = 0;
    expect(installer::verify_table_closure(reader.reader(), tables.root, &closure_workspace));
    expect(closure_workspace.count == tables.storage.size());
}

static void test_table_closure_cycles_faults_and_profiles()
{
    Tables cycle;
    cycle.storage[cycle.root][0] = cycle.root | present;
    expect_bad_closure(cycle, cycle.reader());
    Tables reinterpreted;
    reinterpreted.map(0x800000, 0x800000);
    uint64_t leaf_table = reinterpreted.entry(0x800000, 2) & address_mask;
    reinterpreted.storage[reinterpreted.root][1] = leaf_table | present;
    expect_bad_closure(reinterpreted, reinterpreted.reader());
    Tables missing;
    missing.storage[missing.root][511] = 0x7FFF000 | present;
    expect_bad_closure(missing, missing.reader());
    Tables null_child;
    null_child.storage[null_child.root][0] = present;
    expect_bad_closure(null_child, null_child.reader());
    Tables fault;
    fault.fault_table = fault.root;
    fault.fault_index = 511;
    expect_bad_closure(fault, fault.reader());
    expect(fault.reads == 512);
    Tables leaf_fault;
    leaf_fault.map(0x800000, 0x800000);
    leaf_fault.fault_table = leaf_fault.entry(0x800000, 2) & address_mask;
    leaf_fault.fault_index = 511;
    expect_bad_closure(leaf_fault, leaf_fault.reader());
    Tables invalid_root;
    auto reader = invalid_root.reader();
    expect(!installer::verify_table_closure(reader, invalid_root.root, nullptr));
    expect(!installer::verify_table_closure(reader, 0, &closure_workspace));
    expect(closure_workspace.count == 0 && !invalid_root.reads);
    expect(!installer::verify_table_closure(reader, invalid_root.root + 1, &closure_workspace));
    expect(closure_workspace.count == 0 && !invalid_root.reads);
    reader.read_entry = nullptr;
    expect_bad_closure(invalid_root, reader);
    for (uint8_t width : {0, 31, 53, 64})
    {
        reader = invalid_root.reader();
        reader.physical_bits = width;
        expect_bad_closure(invalid_root, reader);
    }
    reader = invalid_root.reader();
    reader.physical_bits = 32;
    expect(!installer::verify_table_closure(reader, invalid_root.root | (1ULL << 40), &closure_workspace));
    expect(closure_workspace.count == 0 && !invalid_root.reads);
    for (unsigned level = 4; level > 0; --level)
    {
        Tables high;
        high.map(0x800000, 0x800000);
        high.entry(0x800000, level) |= 1ULL << 40;
        reader = high.reader();
        reader.physical_bits = 32;
        expect_bad_closure(high, reader);
        Tables execute_disable;
        execute_disable.map(0x800000, 0x800000);
        execute_disable.entry(0x800000, level) |= nx;
        expect(installer::verify_table_closure(execute_disable.reader(), execute_disable.root, &closure_workspace));
        reader = execute_disable.reader();
        reader.nx_enabled = false;
        expect_bad_closure(execute_disable, reader);
    }
    Tables illegal_pml4;
    illegal_pml4.storage[illegal_pml4.root][0] = 0x800000 | present | huge;
    expect_bad_closure(illegal_pml4, illegal_pml4.reader());
    for (unsigned level : {1, 2, 3})
    {
        uint64_t physical = level == 3 ? 0x80000000 : 0x800000;
        Tables pat;
        pat.map(0x80000000, physical, level, 0, true);
        expect(installer::verify_table_closure(pat.reader(), pat.root, &closure_workspace));
        expect(closure_workspace.count == 5 - level);
        if (level == 3)
        {
            reader = pat.reader();
            reader.gigabyte_pages = false;
            expect_bad_closure(pat, reader);
        }
        if (level > 1)
        {
            pat.entry(0x80000000, level) |= 1ULL << 13;
            expect_bad_closure(pat, pat.reader());
        }
    }
}

static void test_table_closure_workspace_boundary()
{
    Tables tables;
    uint64_t pdpt = tables.allocate();
    tables.storage[tables.root][0] = pdpt | present;
    tables.storage[tables.root][256] = pdpt | present;
    uint64_t remaining = installer::table_workspace_capacity - 2;
    unsigned pdpt_index = 0;
    uint64_t last_pd = 0;
    unsigned next_pt = 0;
    while (remaining)
    {
        last_pd = tables.allocate();
        tables.storage[pdpt][pdpt_index++] = last_pd | present;
        --remaining;
        next_pt = 0;
        while (remaining && next_pt < 512)
        {
            tables.storage[last_pd][next_pt++] = tables.allocate() | present;
            --remaining;
        }
    }
    expect(tables.storage.size() == installer::table_workspace_capacity);
    expect(installer::verify_table_closure(tables.reader(), tables.root, &closure_workspace));
    expect(closure_workspace.count == installer::table_workspace_capacity);
    expect(tables.reads == installer::table_workspace_capacity * 512);
    expect(next_pt < 512);
    tables.storage[last_pd][next_pt] = tables.allocate() | present;
    expect(tables.storage.size() == installer::table_workspace_capacity + 1);
    expect_bad_closure(tables, tables.reader());
    Tables reuse;
    expect(installer::verify_table_closure(reuse.reader(), reuse.root, &closure_workspace));
    expect(closure_workspace.count == 1);
}

static void test_failure_diagnostics()
{
    constexpr uint64_t physical = 0x80000000;
    constexpr uint64_t address  = installer::direct_map_base + physical + 37;
    Tables             tables;
    tables.map(address, physical, 3);
    auto reader                = tables.reader();
    reader.gigabyte_pages      = false;
    installer::Mapping mapping = {};
    expect(!installer::resolve_mapping(reader, tables.root, address, &mapping));
    unsigned reads_without_diagnostics        = tables.reads;
    tables.reads                              = 0;
    installer::BootProofDiagnostic diagnostic = {};
    reader.diagnostic                         = &diagnostic;
    expect(!installer::resolve_mapping(reader, tables.root, address, &mapping));
    expect(tables.reads == reads_without_diagnostics);
    expect(!mapping.physical && !mapping.remaining);
    expect(strcmp(diagnostic.reason, "gigabyte-pages-unsupported") == 0);
    expect(diagnostic.address == address && diagnostic.level == 3);
    expect(diagnostic.index == unsigned((address >> 30) & 511));
    expect(diagnostic.entry == tables.entry(address, 3));
    expect(diagnostic.table != 0);

    diagnostic            = {};
    reader.gigabyte_pages = true;
    expect(installer::resolve_mapping(reader, tables.root, address, &mapping));
    expect(!diagnostic.reason);

    Tables             wrong_physical;
    constexpr uint64_t small_physical = 0x200000;
    wrong_physical.map(installer::direct_map_base + small_physical, small_physical + page);
    reader            = wrong_physical.reader();
    reader.diagnostic = &diagnostic;
    expect(!installer::verify_direct_span(reader, wrong_physical.root, small_physical, page));
    expect(strcmp(diagnostic.reason, "direct-span-wrong-physical") == 0);
    expect(diagnostic.address == installer::direct_map_base + small_physical && diagnostic.bytes == page);
    expect(diagnostic.physical == small_physical + page);
}

static installer::TableReader fallback_reader(Tables &tables)
{
    auto reader                = tables.reader();
    reader.physical_bits       = 36;
    reader.physical_bits_known = false;
    return reader;
}

static void test_fallback_firmware_leaves()
{
    // Reproduce the reported firmware's shared low/HHDM flat 512-GiB map.
    // PDPT[64] is exactly entry 0x1000000083, the first leaf beyond 36 bits.
    constexpr uint64_t high = 1ULL << 36;
    Tables             tables;
    for (uint64_t i = 0; i < 512; ++i)
    {
        uint64_t address = installer::direct_map_base + (i << 30);
        tables.map(address, i << 30, 3);
        tables.entry(address, 3) |= 2;
    }
    tables.storage[tables.root][0]            = tables.storage[tables.root][256];
    auto                           reader     = fallback_reader(tables);
    installer::BootProofDiagnostic diagnostic = {};
    reader.diagnostic                         = &diagnostic;
    expect(installer::verify_table_closure(reader, tables.root, &closure_workspace));
    expect(closure_workspace.count == 2 && tables.reads == 1024);
    expect(closure_workspace.report.high_leaf_count == 448);
    expect(closure_workspace.report.first_table == (tables.storage[tables.root][256] & address_mask));
    expect(closure_workspace.report.first_level == 3 && closure_workspace.report.first_index == 64);
    expect(closure_workspace.report.first_entry == 0x1000000083ULL);
    expect(!diagnostic.reason);
    expect(tables.highest_read < high); // No high leaf target is read.
    expect(installer::verify_direct_span(reader, tables.root, 0x200000, page));

    installer::Mapping mapping = {};
    expect(!installer::resolve_mapping(reader, tables.root, installer::direct_map_base + high, &mapping));
    expect(!mapping.physical && !mapping.remaining);
    expect(strcmp(diagnostic.reason, "entry-physical-width") == 0);
    diagnostic = {};
    expect(!installer::verify_direct_span(reader, tables.root, high, page));
    expect(strcmp(diagnostic.reason, "entry-physical-width") == 0);

    auto handoff          = valid_handoff();
    handoff.root.physical = high;
    Map map(
        {
            {2, high,                    handoff.root.pages  },
            {2, handoff.system.physical, handoff.system.pages},
            {2, 0x80000,                 1                   }
    },
        48);
    installer::BootPackageProof proof = {};
    diagnostic                        = {};
    expect(installer::prove_boot_packages(handoff, map.view(), 0x80003, reader, tables.root, &proof) == -14);
    expect(!proof.valid && !proof.root.start && !proof.system.start);
    expect(strcmp(diagnostic.reason, "entry-physical-width") == 0);

    reader.physical_bits_known = true;
    expect_bad_closure(tables, reader); // Explicitly reported 36 bits stays strict.
    reader.physical_bits = 40;
    diagnostic           = {};
    expect(installer::verify_table_closure(reader, tables.root, &closure_workspace));
    expect(!closure_workspace.report.high_leaf_count && !closure_workspace.report.first_entry);
    expect(installer::resolve_mapping(reader, tables.root, installer::direct_map_base + high, &mapping));
    expect(mapping.physical == high && !diagnostic.reason);

    // A tolerated leaf must not hide an unrelated table/package collision.
    ClosurePackageReader guarded{
        &tables, {{0x200000, 0x202000}, {0x400000, 0x402000}, XJ_INSTALLER_PROFILE_EXT4_PAK2, true}
    };
    tables.storage[tables.root][300] = 0x200000 | present;
    reader                           = guarded.reader();
    reader.physical_bits             = 36;
    reader.physical_bits_known       = false;
    expect_bad_closure(tables, reader);
    expect(guarded.refused == 1);
}

static void test_fallback_leaf_and_table_guards()
{
    constexpr uint64_t high    = 1ULL << 36;
    constexpr uint64_t address = installer::direct_map_base + high;
    for (unsigned level : {1, 2, 3})
    {
        Tables tables;
        tables.map(address, high, level, 0, true); // Preserve PAT at every leaf size.
        auto reader = fallback_reader(tables);
        expect(installer::verify_table_closure(reader, tables.root, &closure_workspace));
        expect(closure_workspace.report.high_leaf_count == 1);
        expect(closure_workspace.report.first_level == level);

        reader.nx_enabled             = false;
        tables.entry(address, level) |= nx;
        expect_bad_closure(tables, reader);
        tables.entry(address, level) &= ~nx;
        reader.nx_enabled             = true;
        if (level > 1)
        {
            tables.entry(address, level) |= 1ULL << 13;
            expect_bad_closure(tables, reader);
            tables.entry(address, level) &= ~(1ULL << 13);
        }
        if (level == 3)
        {
            reader.gigabyte_pages = false;
            expect_bad_closure(tables, reader);
        }
    }
    for (unsigned level : {2, 3, 4})
    {
        Tables tables;
        tables.map(0x800000, 0x800000);
        tables.entry(0x800000, level) |= high;
        expect_bad_closure(tables, fallback_reader(tables));
        expect(tables.highest_read < high); // Reject before reading a high child table.
    }
    Tables illegal_pml4;
    illegal_pml4.storage[illegal_pml4.root][0] = high | present | huge;
    expect_bad_closure(illegal_pml4, fallback_reader(illegal_pml4));
    expect(illegal_pml4.reads == 1);

    // The exception is specific to the missing-width 36-bit fallback.
    Tables other_width;
    other_width.map(address, 1ULL << 40, 3);
    auto reader          = fallback_reader(other_width);
    reader.physical_bits = 40;
    expect_bad_closure(other_width, reader);
}

int main()
{
    test_leaf_sizes_and_boundaries();
    test_user_permissions();
    test_bad_tables_and_addresses();
    test_hardware_profiles();
    test_package_proofs();
    test_large_package_above_4g();
    test_table_closure_sharing_and_package_alias();
    test_table_closure_cycles_faults_and_profiles();
    test_table_closure_workspace_boundary();
    test_failure_diagnostics();
    test_fallback_firmware_leaves();
    test_fallback_leaf_and_table_guards();
    printf("installer_boot_proof: %u checks passed; actual boot_memory/boot_proof, ASan/UBSan\n", checks);
}
