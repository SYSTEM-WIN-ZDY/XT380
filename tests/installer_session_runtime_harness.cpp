// SPDX-License-Identifier: Apache-2.0
// The production runtime, map/PTE proof, parser and policy are linked unchanged.
// Firmware/CPU/allocator/source adapters and the HHDM base are host seams only.
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <installer/boot_proof.h>
#include <installer/context.h>
#include <installer/jobs.h>
#include <installer/package.h>
#include <installer/session.h>
#include <installer/source_lifetime.h>
#include <installer/source_reader.h>
#include <installer_mode.h>
#include <installer_protocol.h>
#include <iterator>
#include <map>
#include <string>
#include <sys/mman.h>
#include <task/pcb.h>
#include <thread>
#include <vector>

static constexpr uint64_t page = 4096, map_physical = 0x100000, root_physical = 0x400000;
static constexpr uint64_t system_physical = 0x500000, kernel_virtual = 0x20000000;
static constexpr uint64_t config_virtual = 0x21000000, stack_virtual = 0x22000000;
static uint64_t root_table, next_table = 0x200000;
static unsigned allocations, frees, source_calls, cpu_calls;
static uint32_t                 cpu_max_extended_leaf = 0x80000008, cpu_physical_bits = 48;
static unsigned fail_allocation;
static int source_result;
static int source_publish_result, source_validation_result;
static int file_prepare_result;
static unsigned file_prepares;
static unsigned source_publishes, source_quarantines;
static std::map<void *, size_t> live_allocations;
static process_control_block trusted_process, user_process;
static thread_control_block trusted_task = {&trusted_process}, user_task = {&user_process};
pcb_t kernel_group = &trusted_process;
static tcb_t current_task = &trusted_task;
static bool scheduler_enabled = true, root_ready = true;
static std::string              serial_log;

void write_serial_fmt_heapless(const char *format, ...)
{
    char    line[512];
    va_list args;
    va_start(args, format);
    int bytes = std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    assert(bytes >= 0 && size_t(bytes) < sizeof(line));
    serial_log.append(line, size_t(bytes));
}

tcb_t get_current_task() { return current_task; }
bool scheduler_is_enabled() { return scheduler_enabled; }
void scheduler_sleep_ns(uint64_t) { assert(false); }
int block_source_match(const XJ_INSTALLER_SOURCE &, BlockExtent *) { return -ENODEV; }
bool installer_root_is_tmpfs_ready() { return root_ready; }

void *runtime_malloc(size_t size)
{
    ++allocations;
    if (allocations == fail_allocation) return nullptr;
    void *pointer = std::malloc(size);
    assert(pointer);
    live_allocations[pointer] = size;
    return pointer;
}

void runtime_free(void *pointer)
{
    if (!pointer) return;
    assert(live_allocations.erase(pointer) == 1);
    ++frees;
    std::free(pointer);
}

uint64_t get_cr3() { ++cpu_calls; return root_table; }
uint64_t get_rsp() { ++cpu_calls; return config_virtual + 0x10000; }
uint64_t rdmsr(uint32_t index)
{
    ++cpu_calls;
    assert(index == 0xc0000080 || index == 0xfe);
    return index == 0xc0000080 ? 1ULL << 11 : 8;
}

void asm_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    ++cpu_calls;
    assert(!subleaf);
    *a = *b = *c = *d = 0;
    if (leaf == 0x80000000)
        *a = cpu_max_extended_leaf;
    else if (leaf == 0x80000008)
    {
        assert(cpu_max_extended_leaf >= leaf);
        *a = cpu_physical_bits;
    }
    else if (leaf == 0x80000001) *d = 1U << 26;
    else assert(false);
}

int installer::retain_source(const XJ_INSTALLER_SOURCE &source, SourceLifetime *output, bool read_only_stream)
{
    ++source_calls;
    assert(output);
    if (source_result == -95) assert(source.status == XJ_INSTALLER_SOURCE_UNSUPPORTED);
    else assert(xj_installer_source_valid(&source));
    *output = {};
    if (source_result) return source_result;
    output->identity = source;
    output->read_only_stream = read_only_stream;
    output->reference.extent = {3, 3, 9, 9, 0, source.physical_bytes};
    output->reference.node = reinterpret_cast<vfs_node *>(0x123000);
    output->lease = 57;
    output->state = 1;
    return 0;
}

int installer::read_stream_source(void *, uint64_t, void *, size_t)
{
    assert(false && "boot/session publication must never read bulk source data");
    return -EIO;
}

int installer::prepare_stream_source(SourceReadContext &context)
{
    assert(context.source && context.source->state == 1 && source_calls == 1 && !source_publishes);
    assert(context.index && context.index->version == 3);
    ++file_prepares;
    return file_prepare_result;
}

int installer::publish_source(SourceLifetime *source)
{
    assert(source && source->state == 1 && source->lease == 57);
    ++source_publishes;
    if (source_publish_result) return source_publish_result;
    source->state = 2;
    return 0;
}

int installer::validate_source(const SourceLifetime &source)
{
    assert(source.state == 2 && source.lease == 57);
    return source_validation_result;
}

void installer::quarantine_source(SourceLifetime *source)
{
    assert(source && source->state == 1);
    source->state = 3;
    ++source_quarantines;
}

vfs_node_t installer::source_node(const SourceLifetime &source)
{
    assert(source.state == 2);
    return source.reference.node;
}

static uint64_t *table(uint64_t physical)
{
    return reinterpret_cast<uint64_t *>(installer::direct_map_base + physical);
}

static uint64_t allocate_table()
{
    uint64_t result = next_table;
    next_table += page;
    assert(next_table < root_physical);
    std::memset(table(result), 0, page);
    return result;
}

static void map_page(uint64_t address, uint64_t physical)
{
    uint64_t current = root_table;
    for (unsigned level = 4; level; --level)
    {
        unsigned index = unsigned(address >> (12 + 9 * (level - 1))) & 511;
        uint64_t &entry = table(current)[index];
        if (level == 1)
        {
            entry = physical | 3;
            return;
        }
        if (!entry) entry = allocate_table() | 3;
        current = entry & 0x000ffffffffff000ULL;
    }
    assert(false);
}

static void map_span(uint64_t address, uint64_t physical, uint64_t bytes)
{
    for (uint64_t offset = 0; offset < bytes; offset += page) map_page(address + offset, physical + offset);
}

static std::vector<uint8_t> read_file(const char *path)
{
    std::ifstream file(path, std::ios::binary);
    assert(file);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

static void put_descriptor(uint8_t *to, uint32_t type, uint64_t physical, uint64_t pages)
{
    std::memset(to, 0, 56);
    std::memcpy(to, &type, 4);
    std::memcpy(to + 8, &physical, 8);
    std::memcpy(to + 24, &pages, 8);
}

static XJ_INSTALLER_SOURCE supported_source()
{
    const uint8_t path[] = {2,1,12,0,0xd0,0x41,3,0x0a,0,0,0,0,
                            1,1,6,0,0,0x1f, 3,0x12,10,0,0,0,0xff,0xff,0,0, 0x7f,0xff,4,0};
    XJ_INSTALLER_PATH_INFO parsed = {};
    assert(xj_installer_parse_device_path(path, sizeof(path), &parsed) == XJ_INSTALLER_SOURCE_SUPPORTED);
    auto source = parsed.identity;
    source.pci[0].bus = 0;
    source.physical_block_size = source.volume_block_size = 512;
    source.physical_bytes = source.volume_bytes = 1ULL << 30;
    assert(xj_installer_source_valid(&source));
    return source;
}

static BOOT_CONFIG configuration(const std::vector<uint8_t> &root, const std::vector<uint8_t> &system)
{
    BOOT_CONFIG config = {};
    config.MemoryMap.Buffer = reinterpret_cast<void *>(map_physical);
    config.MemoryMap.MapSize = 112;
    config.MemoryMap.DescriptorSize = 56;
    config.boot_flags = BOOT_FLAG_INSTALLER | BOOT_FLAG_INSTALLER_HANDOFF;
    config.installer_root_pak = root_physical;
    config.installer_root_pak_size = root.size();
    config.system_payload_pak = system_physical;
    config.system_payload_pak_size = system.size();
    for (void *&stack : config.temp_stack) stack = reinterpret_cast<void *>(stack_virtual);
    config.saved_mtrrs = reinterpret_cast<uint64_t *>(0xc00000);
    auto &handoff = config.installer_handoff;
    handoff.magic = XJ_INSTALLER_HANDOFF_MAGIC;
    handoff.version = XJ_INSTALLER_HANDOFF_VERSION;
    handoff.bytes = sizeof(handoff);
    handoff.root_format = XJ_INSTALLER_FORMAT_PAK1;
    handoff.system_profile = XJ_INSTALLER_PROFILE_EXT4_PAK2;
    handoff.root = {root_physical, root.size(), (root.size() + page - 1) / page};
    handoff.system = {system_physical, system.size(), (system.size() + page - 1) / page};
    handoff.loader_image_physical = 0x800000;
    handoff.loader_image_bytes = 0x10000;
    handoff.source = supported_source();
    return config;
}

static void assert_unavailable()
{
    installer::SessionSnapshot snapshot = {};
    installer::session_snapshot(&snapshot);
    assert(!snapshot.ready);
    for (auto operation : {installer::EntryOperation::legacy_start, installer::EntryOperation::legacy_rescue_boot,
                            installer::EntryOperation::native_fresh})
    {
        installer::WritePolicyRequest request = {operation, 0, 0, 15, snapshot.epoch};
        assert(installer::session_write_policy(request) < 0);
    }
}

static void assert_ready()
{
    installer::SessionSnapshot snapshot = {};
    assert(installer::session_snapshot(&snapshot) && snapshot.epoch == 1 && snapshot.ready);
    assert(snapshot.profile == XJ_INSTALLER_PROFILE_EXT4_PAK2);
    installer::JobSessionView view = {};
    assert(installer::session_job_view(&view) && view.ready && view.epoch == snapshot.epoch);
    assert(view.profile == snapshot.profile && view.language == uint32_t(-1));
    assert(view.components == XJ380_INSTALLER_COMPONENT_ALL);
    assert(installer::session_validate_job_view(view) == 0);
    // Native admission does not reopen either legacy target-writing entry.
    for (auto operation : {installer::EntryOperation::legacy_start, installer::EntryOperation::legacy_rescue_boot})
    {
        installer::WritePolicyRequest request = {operation, 0, 0, 15, snapshot.epoch};
        assert(installer::session_write_policy(request) == -95);
    }
}

static void test_activation(const std::string &scenario, const installer::JobSessionView &before)
{
    assert_unavailable();
    assert(!before.ready);
    int expected = 0;
    if (scenario == "activation-null-task") { current_task = nullptr; expected = -13; }
    if (scenario == "activation-user-task") { current_task = &user_task; expected = -13; }
    if (scenario == "activation-null-group") { kernel_group = nullptr; expected = -13; }
    if (scenario == "activation-scheduler-disabled") { scheduler_enabled = false; expected = -19; }
    if (scenario == "activation-root-notready") { root_ready = false; expected = -19; }
    if (scenario == "activation-source-invalid") { source_validation_result = -116; expected = -116; }
    if (scenario == "activation-revoke-before")
    {
        installer::session_revoke_native();
        installer::session_revoke_native();
        assert(installer::session_activate_native() == -16);
        assert_unavailable();
        return;
    }
    if (scenario == "activation-concurrent" || scenario == "activation-revoke-race")
    {
        constexpr unsigned count = 16;
        std::atomic<bool> start{false};
        std::atomic<unsigned> waiting{0};
        std::vector<int> results(count);
        std::vector<std::thread> callers;
        for (unsigned index = 0; index < count; ++index)
            callers.emplace_back([&, index] {
                waiting.fetch_add(1, std::memory_order_release);
                while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
                results[index] = installer::session_activate_native();
            });
        bool revoke = scenario == "activation-revoke-race";
        if (revoke)
            callers.emplace_back([&] {
                waiting.fetch_add(1, std::memory_order_release);
                while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
                installer::session_revoke_native();
            });
        while (waiting.load(std::memory_order_acquire) != count + unsigned(revoke)) std::this_thread::yield();
        start.store(true, std::memory_order_release);
        for (auto &caller : callers) caller.join();
        unsigned admitted = 0;
        for (int result : results)
        {
            assert(result == 0 || result == -16);
            admitted += result == 0;
        }
        assert(admitted <= 1);
        if (revoke)
        {
            // Whether activation wins a CAS first or not, the final revoke
            // cannot be overwritten and every subsequent write is refused.
            assert_unavailable();
            assert(installer::session_activate_native() == -16);
            return;
        }
        assert(admitted == 1);
    }
    else
    {
        assert(installer::session_activate_native() == expected);
        if (expected)
        {
            assert_unavailable();
            current_task = &trusted_task;
            kernel_group = &trusted_process;
            scheduler_enabled = root_ready = true;
            source_validation_result = 0;
            // A rejected precondition cannot consume the one-shot admission.
            assert(installer::session_activate_native() == 0);
        }
    }
    assert(installer::session_activate_native() == -16);
    if (scenario == "activation-fat32")
    {
        installer::JobSessionView view = {};
        installer::SessionSnapshot snapshot = {};
        assert(installer::session_job_view(&view) && !view.ready);
        assert(installer::session_snapshot(&snapshot) && !snapshot.ready);
        assert(view.profile == XJ_INSTALLER_PROFILE_FAT32_PAK1 && view.profile == snapshot.profile);
        assert(installer::session_validate_job_view(view) == -19);
        installer::session_revoke_native();
        assert(installer::session_activate_native() == -16);
        assert_unavailable();
        return;
    }
    assert_ready();
    installer::JobSessionView active = {};
    assert(installer::session_job_view(&active));
    assert(installer::session_validate_job_view(before) == -116);
    // The ready bit does not authorize a stale or changed borrowed snapshot.
#define CHECK_CHANGED(member, value) \
    do { auto changed = active; changed.member = (value); \
         assert(installer::session_validate_job_view(changed) == -116); } while (false)
    CHECK_CHANGED(ready, false);
    CHECK_CHANGED(epoch, active.epoch + 1);
    CHECK_CHANGED(profile, XJ_INSTALLER_PROFILE_FAT32_PAK1);
    CHECK_CHANGED(components, 1);
    CHECK_CHANGED(language, 0);
    CHECK_CHANGED(source, nullptr);
    CHECK_CHANGED(package, nullptr);
    CHECK_CHANGED(package_bytes, active.package_bytes + 1);
    CHECK_CHANGED(source_extent.device, active.source_extent.device + 1);
    CHECK_CHANGED(source_extent.physical_device, active.source_extent.physical_device + 1);
    CHECK_CHANGED(source_extent.generation, active.source_extent.generation + 1);
    CHECK_CHANGED(source_extent.physical_generation, active.source_extent.physical_generation + 1);
    CHECK_CHANGED(source_extent.start, active.source_extent.start + 1);
    CHECK_CHANGED(source_extent.bytes, active.source_extent.bytes + 1);
#undef CHECK_CHANGED
    if (scenario == "activation-root-lost")
    {
        root_ready = false;
        assert_unavailable();
        installer::JobSessionView unavailable = {};
        assert(installer::session_job_view(&unavailable) && !unavailable.ready);
        assert(installer::session_validate_job_view(active) == -19);
        root_ready = true;
    }
    if (scenario == "activation-source-lost")
    {
        source_validation_result = -116;
        assert_unavailable();
        installer::JobSessionView unavailable = {};
        assert(!installer::session_job_view(&unavailable) && !unavailable.ready);
        assert(installer::session_validate_job_view(active) == -19);
        source_validation_result = 0;
    }
    installer::session_revoke_native();
    installer::session_revoke_native();
    assert_unavailable();
    assert(installer::session_validate_job_view(active) == -19);
    assert(installer::session_activate_native() == -16);
}

static BOOT_CONFIG g_kernel_boot_config;
static void product_copy(const void *BootConfigIn)
{
#include "product_copy.inc"
}
static void provider_copy(const void *BootConfigIn)
{
#include "provider_copy.inc"
}

static void legacy_guard(bool installer_intent)
{
    assert(BOOT_CONFIG_LEGACY_BYTES < page);
    auto *storage = static_cast<uint8_t *>(mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE,
                                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(storage != MAP_FAILED);
    assert(mprotect(storage + page, page, PROT_NONE) == 0);
    auto *legacy = reinterpret_cast<BOOT_CONFIG *>(storage + page - BOOT_CONFIG_LEGACY_BYTES);
    std::memset(legacy, 0, BOOT_CONFIG_LEGACY_BYTES);
    legacy->boot_flags = installer_intent ? BOOT_FLAG_INSTALLER : 0;
    product_copy(legacy);
    assert(!g_kernel_boot_config.installer_handoff.magic);
    provider_copy(legacy);
    assert(!g_kernel_boot_config.installer_handoff.magic);
    assert(installer::session_boot_prepare(*legacy, legacy) == (installer_intent ? -95 : 0));
    assert(installer::session_activate_native() == -19);
    assert(!allocations && !source_calls && !cpu_calls);
    assert_unavailable();
    munmap(storage, 2 * page);
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    std::string scenario = argv[1];
    const bool  fallback = scenario.rfind("fallback-", 0) == 0;
    if (fallback) cpu_max_extended_leaf = 0x80000001;
    if (scenario == "cpuid36-wide") cpu_physical_bits = 36;
    if (scenario == "cpuid40-wide") cpu_physical_bits = 40;
    if (scenario == "legacy" || scenario == "normal")
    {
        legacy_guard(scenario == "legacy");
        std::printf("runtime %s passed\n", argv[1]);
        return 0;
    }
    void *mapping = mmap(reinterpret_cast<void *>(installer::direct_map_base), 32ULL << 20,
                         PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(mapping == reinterpret_cast<void *>(installer::direct_map_base));
    root_table = allocate_table();
    auto root = read_file(argv[2]), system = read_file(argv[3]), legacy = read_file(argv[4]);
    if (scenario == "root-pak2") root = system;
    if (scenario == "ext4-pak1" || scenario == "fat32-valid" || scenario == "activation-fat32") system = legacy;
    if (scenario == "root-malformed") root.pop_back();
    if (scenario == "late-crc") system.back() ^= 0x80;
    const bool dual = scenario.rfind("dual-", 0) == 0;
    const bool streaming = scenario.rfind("stream-", 0) == 0;
    if (streaming)
    {
        system = read_file((std::string(argv[3]) + ".index").c_str());
        if (scenario == "stream-header") system[80] = 1;
        if (scenario == "stream-metadata") system[130] ^= 0x80;
        if (scenario.rfind("stream-files-", 0) == 0)
        {
            system[8] = 3;
            uint64_t table = 0;
            for (unsigned i = 0; i < 8; ++i) table |= uint64_t(system[72 + i]) << (8 * i);
            std::memset(system.data() + table + 8, 0, 8);
            auto repair = [&](size_t at, uint32_t value)
            { for (unsigned i = 0; i < 4; ++i) system[at + i] = uint8_t(value >> (8 * i)); };
            repair(120, xjpak2::crc32c(system.data() + 128, system.size() - 128));
            repair(124, xjpak2::crc32c(system.data(), 124));
            if (scenario == "stream-files-failure") file_prepare_result = -ESTALE;
        }
    }
    if (dual)
    {
        auto ext4 = system;
        system.assign(64, 0);
        std::memcpy(system.data(), "XJDUAL01", 8);
        auto field = [&](size_t offset, uint64_t value)
        { for (unsigned i = 0; i < 8; ++i) system[offset + i] = uint8_t(value >> (8 * i)); };
        field(8, 1); field(16, 64); field(24, ext4.size());
        field(32, 64 + ext4.size()); field(40, legacy.size());
        system.insert(system.end(), ext4.begin(), ext4.end());
        system.insert(system.end(), legacy.begin(), legacy.end());
        if (scenario == "dual-header") system[48] = 1;
        if (scenario == "dual-fat32-corrupt") system[64 + ext4.size()] = 'Y';
    }
    BOOT_CONFIG config = configuration(root, system);
    if (dual) config.installer_handoff.system_profile = XJ_INSTALLER_PROFILE_DUAL;
    if (streaming)
    {
        config.installer_handoff.system_profile = XJ_INSTALLER_PROFILE_STREAM_INDEX;
        config.installer_handoff.source.flags |= XJ_INSTALLER_SOURCE_READ_ONLY;
    }
    if (scenario == "fat32-pak2" || scenario == "fat32-valid" || scenario == "activation-fat32")
        config.installer_handoff.system_profile = XJ_INSTALLER_PROFILE_FAT32_PAK1;
    std::memcpy(reinterpret_cast<void *>(installer::direct_map_base + root_physical), root.data(), root.size());
    std::memcpy(reinterpret_cast<void *>(installer::direct_map_base + system_physical), system.data(), system.size());
    auto *map = reinterpret_cast<uint8_t *>(installer::direct_map_base + map_physical);
    put_descriptor(map, 2, map_physical, 4096);
    uint64_t allocatable_pages = 32768;
    if (scenario == "arena-budget") allocatable_pages = 1;
    if (scenario == "root-view-budget") allocatable_pages = 8;
    if (scenario == "root-budget-above64") allocatable_pages = (1ULL << 30) / 4096;
    if (scenario == "root-budget-cap") allocatable_pages = (8ULL << 30) / 4096;
    put_descriptor(map + 56, 7, 0x2000000, allocatable_pages);
    map_span(installer::direct_map_base + root_physical, root_physical, config.installer_handoff.root.pages * page);
    map_span(installer::direct_map_base + system_physical, system_physical,
             config.installer_handoff.system.pages * page);
    map_span(kernel_virtual, 0x900000, 0x8000);
    map_span(config_virtual, 0xb00000, sizeof(config));
    map_span(config_virtual + 0x10000, 0xb10000, page);
    map_span(stack_virtual, 0xa00000, 262144);
    map_span(installer::direct_map_base + 0xc00000, 0xc00000, page);

    int expected_boot = 0, expected_package = 0;
    constexpr uint64_t high_physical = 1ULL << 36;
    if (scenario == "fallback-wide-leaf" || scenario == "cpuid36-wide" || scenario == "cpuid40-wide")
    {
        // The exact reported leaf is in a branch unused by every required
        // package/kernel/config/stack lookup. Only closure must tolerate it.
        uint64_t pdpt = allocate_table();
        assert(!table(root_table)[1]);
        table(root_table)[1] = pdpt | 3;
        table(pdpt)[64]      = 0x1000000083ULL;
        if (scenario == "cpuid36-wide") expected_boot = -14;
    }
    if (scenario == "fallback-package-high")
    {
        map_page(installer::direct_map_base + root_physical, high_physical);
        expected_boot = -14;
    }
    if (scenario == "fallback-kernel-high")
    {
        map_page(kernel_virtual, high_physical);
        expected_boot = -14;
    }
    if (scenario == "fallback-config-high")
    {
        map_page(config_virtual, high_physical);
        expected_boot = -14;
    }
    if (scenario == "fallback-bsp-stack-high")
    {
        map_page(config_virtual + 0x10000, high_physical);
        expected_boot = -14;
    }
    if (scenario == "fallback-ap-stack-high")
    {
        map_page(stack_virtual, high_physical);
        expected_boot = -14;
    }
    if (scenario == "fallback-mtrr-high")
    {
        map_page(installer::direct_map_base + 0xc00000, high_physical);
        expected_boot = -14;
    }
    if (scenario == "fallback-high-table")
    {
        assert(!table(root_table)[1]);
        table(root_table)[1] = high_physical | 3;
        expected_boot        = -14;
    }
    if (scenario == "bad-profile") { config.installer_handoff.system_profile = 99; expected_boot = -95; }
    if (scenario == "package-alias")
    {
        config.installer_handoff.system.physical = config.system_payload_pak = root_physical;
        expected_boot = -95;
    }
    if (scenario == "legacy-span-mismatch") { config.installer_root_pak += page; expected_boot = -22; }
    if (scenario == "bad-map") { config.MemoryMap.DescriptorSize = 0; expected_boot = -14; }
    if (scenario == "loader-alias")
    {
        config.installer_handoff.loader_image_physical = root_physical;
        config.installer_handoff.loader_image_bytes = root.size();
        expected_boot = -14;
    }
    if (scenario == "kernel-alias") { map_page(kernel_virtual, root_physical); expected_boot = -14; }
    if (scenario == "config-alias") { map_page(config_virtual, root_physical); expected_boot = -14; }
    if (scenario == "stack-alias") { map_page(stack_virtual, root_physical); expected_boot = -14; }
    if (scenario == "mtrr-alias")
    {
        config.saved_mtrrs = reinterpret_cast<uint64_t *>(root_physical);
        expected_boot = -14;
    }
    if (scenario == "mtrr-outside-map")
    {
        config.saved_mtrrs = reinterpret_cast<uint64_t *>(UINT64_MAX);
        expected_boot = -14;
    }
    if (scenario == "table-alias")
    {
        config.installer_handoff.root.physical = config.installer_root_pak = root_table;
        expected_boot = -14;
    }
    if (scenario == "hidden-table-alias" || scenario == "fallback-hidden-table-alias")
    {
        // Every queried virtual address lives in PML4[0]. This other active
        // branch is never visited by any package/kernel/config/stack lookup.
        // Its claimed next-level table must still not alias package storage.
        assert(!table(root_table)[1]);
        table(root_table)[1] = root_physical | 3;
        // Reject the ownership collision before reading a single package byte.
        assert(mprotect(reinterpret_cast<void *>(installer::direct_map_base + root_physical),
                        config.installer_handoff.root.pages * page, PROT_NONE) == 0);
        expected_boot = -14;
    }
    if (scenario == "table-efi-type" || scenario == "fallback-table-efi-type")
    {
        // Isolate the root table's EFI ownership from otherwise valid package
        // spans. Rejection and diagnostics must not dereference that table.
        put_descriptor(map, 2, map_physical, (root_table - map_physical) / page);
        put_descriptor(map + 56, 9, root_table, 1);
        put_descriptor(map + 112, 2, root_table + page, (0x1100000 - root_table - page) / page);
        put_descriptor(map + 168, 7, 0x2000000, 32768);
        config.MemoryMap.MapSize = 224;
        assert(mprotect(table(root_table), page, PROT_NONE) == 0);
        expected_boot = -14;
    }
    if (scenario == "map-dump-limit")
    {
        for (unsigned i = 1; i <= 300; ++i)
            put_descriptor(map + i * 56, 7, 0x2000000 + (i - 1) * page, 1);
        config.MemoryMap.MapSize = 301 * 56;
        map_page(kernel_virtual, root_physical);
        expected_boot = -14;
    }
    if (scenario == "shared-table-branch")
    {
        // Firmware's low and HHDM aliases may legitimately share one PDPT.
        // Full closure must visit it once at the same level, without rejection.
        assert(table(root_table)[0] && !table(root_table)[1]);
        table(root_table)[1] = table(root_table)[0];
    }
    if (scenario == "missing-page")
    {
        // A non-present PTE is not a mapped immutable package span.
        map_page(installer::direct_map_base + root_physical, 0);
        uint64_t current = root_table;
        uint64_t address = installer::direct_map_base + root_physical;
        for (unsigned level = 4; level > 1; --level)
            current = table(current)[unsigned(address >> (12 + 9 * (level - 1))) & 511] & 0x000ffffffffff000ULL;
        table(current)[unsigned(address >> 12) & 511] = 0;
        expected_boot = -14;
    }
    if (scenario == "source-unsupported")
    {
        config.installer_handoff.source = {};
        config.installer_handoff.source.status = XJ_INSTALLER_SOURCE_UNSUPPORTED;
        source_result = -95;
    }
    if (scenario == "source-stale") source_result = -116;
    if (scenario == "source-missing") source_result = -19;
    if (scenario == "source-publish-failure") source_publish_result = -5;
    if (scenario == "root-pak2" || scenario == "ext4-pak1" || scenario == "fat32-pak2") expected_package = -95;
    if (scenario == "root-malformed") expected_package = -7; // Declared payload exceeds the available span.
    if (scenario == "late-crc" || scenario == "dual-header" || scenario == "dual-fat32-corrupt") expected_package = -22;
    if (scenario == "stream-header" || scenario == "stream-metadata") expected_package = -22;
    if (scenario == "oom-root") { fail_allocation = 1; expected_package = -12; }
    if (scenario == "oom-system") { fail_allocation = 2; expected_package = -12; }
    if (scenario == "arena-budget") expected_package = -12;

    int result = installer::session_boot_prepare(config, reinterpret_cast<void *>(config_virtual));
    assert(result == expected_boot);
    assert(!allocations && !source_calls);
    if (fallback)
        assert(serial_log.find("physical_bits=36 width_source=fallback") != std::string::npos);
    else if (scenario == "cpuid36-wide")
        assert(serial_log.find("physical_bits=36 width_source=cpuid") != std::string::npos);
    else if (scenario == "cpuid40-wide")
        assert(serial_log.find("physical_bits=40 width_source=cpuid") != std::string::npos);
    if (scenario == "fallback-wide-leaf")
    {
        assert(serial_log.find("fallback high leaves count=1 first_table=0x") != std::string::npos);
        assert(serial_log.find("level=3 index=64 entry=0x1000000083") != std::string::npos);
        assert(serial_log.find("ownership only, translations remain strict") != std::string::npos);
    }
    else
        assert(serial_log.find("fallback high leaves count=") == std::string::npos);
    if (expected_boot)
    {
        assert(serial_log.find("installer: memory proof failed stage=") != std::string::npos);
        assert(serial_log.find("installer: memory proof passed") == std::string::npos);
        const std::pair<const char *, const char *> stages[] = {
            {"bad-profile",                 "handoff-invalid"              },
            {"package-alias",               "handoff-invalid"              },
            {"legacy-span-mismatch",        "legacy-span-mismatch"         },
            {"bad-map",                     "memory-map-invalid"           },
            {"loader-alias",                "package-ownership-and-mapping"},
            {"kernel-alias",                "kernel-mapping"               },
            {"config-alias",                "boot-config-mapping"          },
            {"stack-alias",                 "ap-stack-mapping"             },
            {"mtrr-alias",                  "mtrr-mapping"                 },
            {"mtrr-outside-map",            "mtrr-bounds"                  },
            {"table-alias",                 "package-ownership-and-mapping"},
            {"hidden-table-alias",          "table-closure"                },
            {"missing-page",                "package-ownership-and-mapping"},
            {"table-efi-type",              "package-ownership-and-mapping"},
            {"map-dump-limit",              "kernel-mapping"               },
            {"cpuid36-wide",                "table-closure"                },
            {"fallback-package-high",       "package-ownership-and-mapping"},
            {"fallback-kernel-high",        "kernel-mapping"               },
            {"fallback-config-high",        "boot-config-mapping"          },
            {"fallback-bsp-stack-high",     "bsp-stack-mapping"            },
            {"fallback-ap-stack-high",      "ap-stack-mapping"             },
            {"fallback-mtrr-high",          "mtrr-mapping"                 },
            {"fallback-high-table",         "table-closure"                },
            {"fallback-hidden-table-alias", "table-closure"                },
            {"fallback-table-efi-type",     "package-ownership-and-mapping"},
        };
        for (const auto &stage : stages)
            if (scenario == stage.first)
                assert(serial_log.find(std::string("failed stage=") + stage.second +
                                       " error=" + std::to_string(expected_boot)) != std::string::npos);
        if (scenario == "missing-page")
        {
            assert(serial_log.find("reason=entry-not-present") != std::string::npos);
            assert(serial_log.find("level=1") != std::string::npos);
        }
        if (scenario == "table-efi-type" || scenario == "fallback-table-efi-type")
        {
            assert(serial_log.find("table owner found=1 type=9 start=0x200000") != std::string::npos);
            assert(serial_log.find("reason=efi-ownership table=0x200000 index=") != std::string::npos);
            assert(serial_log.find("reason=table-read-failed") != std::string::npos);
            assert(serial_log.find("EFI[1] type=9 physical=0x200000") != std::string::npos);
        }
        if (scenario == "fallback-high-table")
        {
            assert(serial_log.find("reason=entry-physical-width") != std::string::npos);
            assert(serial_log.find("table-read failed") == std::string::npos);
        }
        if (scenario == "fallback-hidden-table-alias")
            assert(serial_log.find("reason=package-overlap") != std::string::npos);
        if (scenario == "map-dump-limit")
        {
            assert(serial_log.find("EFI[255]") != std::string::npos);
            assert(serial_log.find("EFI[256]") == std::string::npos);
            assert(serial_log.find("dump truncated shown=256 total=301") != std::string::npos);
        }
    }
    else
    {
        assert(serial_log.find("installer: memory proof passed tables=") != std::string::npos);
        assert(serial_log.find("installer: memory proof failed") == std::string::npos);
        if (scenario == "root-budget-above64")
            assert(serial_log.find("arena_budget=0x4000000 root_budget=0x8000000\n") != std::string::npos);
        if (scenario == "root-budget-cap")
            assert(serial_log.find("arena_budget=0x4000000 root_budget=0x10000000\n") != std::string::npos);
    }
    assert_unavailable();
    assert(installer::session_activate_native() == -19);
    assert(installer::session_boot_prepare(config, reinterpret_cast<void *>(config_virtual)) == -16);
    assert(serial_log.find("failed stage=session-state error=-16") != std::string::npos);
    if (expected_boot)
    {
        assert(installer::session_packages_prepare() == -19);
        assert(installer::session_source_prepare() == -19);
    }
    else
    {
        result = installer::session_packages_prepare();
        if (result != expected_package)
            std::fprintf(stderr, "scenario %s package result=%d expected=%d\n", argv[1], result, expected_package);
        assert(result == expected_package);
        assert(!source_calls);
        assert_unavailable();
        assert(installer::session_activate_native() == -19);
        if (expected_package)
        {
            assert(live_allocations.empty());
            assert(installer::session_packages_prepare() == -19);
            assert(installer::session_source_prepare() == -19);
        }
        else
        {
        assert(live_allocations.size() == 2U);
            installer::SessionSnapshot snapshot = {};
            assert(installer::session_snapshot(&snapshot) && snapshot.epoch == 1 && !snapshot.ready);
            assert(snapshot.profile == config.installer_handoff.system_profile);
            unsigned before = allocations;
            assert(installer::session_packages_prepare() == -19 && allocations == before);
            int expected_source = source_result ? source_result :
                                  file_prepare_result ? file_prepare_result : source_publish_result;
            assert(installer::session_source_prepare() == expected_source && source_calls == 1);
            assert(file_prepares == (scenario.rfind("stream-files-", 0) == 0 ? 1U : 0U));
            if (file_prepare_result) assert(source_publishes == 0 && source_quarantines == 1);
            assert_unavailable();
            if (!expected_source)
            {
                assert(source_publishes == 1 && !source_quarantines);
                assert(installer::session_snapshot(&snapshot) && !snapshot.ready);
                xjpak2::Plan root_view;
                uint64_t epoch = 0;
                if (scenario == "root-view-budget")
                {
                    unsigned before_view = allocations;
                    assert(installer::session_root_package_view(&root_view, &epoch) == -12);
                    assert(!root_view.validated && !root_view.records && !epoch && allocations == before_view);
                    assert(serial_log.find("installer: root memory budget failed entries=2") != std::string::npos);
                    assert(serial_log.find("budget_bytes=4096 error=-12") != std::string::npos);
                    std::printf("runtime %s passed\n", argv[1]);
                    return 0;
                }
                assert(!installer::session_root_package_view(&root_view, &epoch) && epoch == 1);
                assert(root_view.validated && root_view.legacy_v1 && root_view.count == 1);
                installer::JobSessionView job_view = {};
                assert(installer::session_job_view(&job_view) && !job_view.ready);
                assert(job_view.source && job_view.source_extent.generation == 9 &&
                       job_view.language == uint32_t(-1) && job_view.components == XJ380_INSTALLER_COMPONENT_ALL);
                job_view.ready = true;
                assert(installer::session_validate_job_view(job_view) == -19);
                if (scenario == "dual-ready")
                {
                    assert(!job_view.fat32_package && !job_view.fat32_package_bytes);
                    assert(job_view.package_bytes < system.size());
                    assert(installer::session_activate_native() == 0);
                    assert(installer::session_job_view(&job_view) && job_view.ready);
                    assert(installer::session_validate_job_view(job_view) == 0);
                    auto changed = job_view; ++changed.fat32_package_bytes;
                    assert(installer::session_validate_job_view(changed) == -116);
                    installer::session_revoke_native();
                }
                if (scenario == "stream-ready" || scenario == "stream-files-ready")
                {
                    assert(!job_view.fat32_package && !job_view.fat32_package_bytes &&
                           job_view.source_reader.read && job_view.source_reader.context);
                    assert(job_view.source_reader.bytes > 0 && job_view.package_bytes < system.size());
                    assert(installer::session_activate_native() == 0);
                    assert(installer::session_job_view(&job_view) && job_view.ready);
                    assert(installer::session_validate_job_view(job_view) == 0);
                    auto changed = job_view; ++changed.source_reader.bytes;
                    assert(installer::session_validate_job_view(changed) == -116);
                    changed = job_view; changed.source_reader.context = nullptr;
                    assert(installer::session_validate_job_view(changed) == -116);
                    installer::session_revoke_native();
                }
                if (scenario == "retained-source-invalidated")
                {
                    source_validation_result = -116;
                    assert(installer::session_root_package_view(&root_view, &epoch) == -116);
                    assert(!root_view.validated && !epoch);
                    assert(!installer::session_job_view(&job_view) && !job_view.ready);
                }
                if (scenario.rfind("activation-", 0) == 0)
                {
                    job_view.ready = false;
                    test_activation(scenario, job_view);
                }
            }
            else
            {
                assert(!installer::session_snapshot(&snapshot) && !snapshot.epoch);
                assert(installer::session_activate_native() == -19);
            }
            if (source_publish_result) assert(source_publishes == 1 && source_quarantines == 1);
            assert(installer::session_source_prepare() == -19 && source_calls == 1);
            // Successful immutable arenas intentionally remain boot-lived.
            assert(live_allocations.size() == 2U);
        }
    }
    assert_unavailable();
    std::printf("runtime %s passed: allocations=%u frees=%u retained=%zu source=%u\n",
                argv[1], allocations, frees, live_allocations.size(), source_calls);
}
