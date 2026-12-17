// SPDX-License-Identifier: Apache-2.0
// Reuse only host platform seams. Both filesystem children execute actual code.
#define main original_esp_platform_main
#include "factory_esp_platform.inc"
#undef main
#include <installer/factory.h>
#include <installer/partition_install.h>
#include <installer/ext4_import.h>
#include <installer/ext4_verify.h>
#include <installer/esp_verify.h>
#include <fs/ext4/ext4.h>
#include "../OpenXJ380/driver/fs/ext4/format.h"
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include <memory>

static int boot_entry_failure;


static unsigned failed_allocation;
static void *factory_malloc(size_t bytes)
{
    assert(!spin_depth && !host_lock_depth);
    if (++allocations == failed_allocation) return nullptr;
    void *p = std::malloc(bytes); assert(p && live.insert(p).second); return p;
}
static void *factory_calloc(size_t count, size_t bytes)
{
    assert(!count || bytes <= size_t(-1) / count);
    void *p = factory_malloc(count * bytes); if (p) std::memset(p, 0, count * bytes); return p;
}

// The ext4 build adapter timestamps its progress callbacks.
static uint64_t nanoTime()
{
    static uint64_t ticks = 0;
    return ++ticks;
}

static void scheduler_sleep_ns(uint64_t ns)
{
    assert(ns == 100000 && !spin_depth && !host_lock_depth);
    std::this_thread::yield();
}

static mutex_t operation_lock;
struct Mount { bool io_failed = false; BlockAccessToken lease = 0; };
static Mount *mounts[16];
#include "ext4_context.inc"
static FormatContext *format_contexts;
#include "ext4_guard.inc"
#include "ext4_callbacks.inc"
#define malloc factory_malloc
#define calloc factory_calloc
#define free observe_free
#include "ext4_build.inc"
#include "factory_production.inc"
#undef malloc
#undef calloc
#undef free

int installer_register_boot_entry(const xjinstaller::PartitionInstall *selected)
{
    assert(selected && selected->esp_number && selected->root_number);
    return boot_entry_failure;
}

static constexpr uint64_t FactoryBytes = 128 * MiB;
static vfs_node source_node;
static std::vector<uint8_t> input;
static xjinstaller::FactoryOptions factory_options;
static xjinstaller::FactoryStatus factory_status;
static unsigned cut_at, cut_seen;
static char cut_kind;
static std::string activation_failure;
static bool persisted, activation_written, factory_stopped, reuse_guard;
static unsigned factory_stop_requests;
static std::vector<uint8_t> source_data;
static unsigned source_reads, source_failure, source_corruption, source_stop_requests;
static bool source_stopped;
static uint64_t activation_offset, prior_binding_offset;
static uint8_t pending_activation[512];

static void observe_factory_io(vfs_node_t selected)
{
    assert(!spin_depth && !host_lock_depth && selected == &node && current && current->ime_storage_depth);
    assert(contexts && contexts->published && contexts->target == &node && contexts->source == &source_node);
    assert(live.count(contexts) && contexts->pinned && node.refcount >= 2 && source_node.refcount == 2);
    assert(live.count(contexts->gpt) && live.count(contexts->readback) && live.count(contexts->format));
    assert(!factory_stopped && !source_stopped);
}

static int factory_source_read(void *opaque, uint64_t offset, void *output, size_t bytes)
{
    assert(opaque == &source_data && offset <= source_data.size() && bytes <= source_data.size() - offset);
    assert(!spin_depth && !host_lock_depth && scheduler_enabled && interrupts_enabled);
    assert(!factory_stopped && !source_stopped && bytes <= 131072);
    assert(contexts && contexts->published && contexts->pinned && live.count(contexts));
    ++source_reads;
    if (source_reads == source_failure)
    {
        source_stopped = true; source_stop_requests = requests();
        return -EIO;
    }
    std::memcpy(output, source_data.data() + offset, bytes);
    if (source_reads == source_corruption && bytes) static_cast<uint8_t *>(output)[0] ^= 1;
    return 0;
}
static void factory_stop()
{
    assert(!factory_stopped); factory_stopped = true; factory_stop_requests = requests();
}
static bool cut(char kind)
{
    if (kind == 'R') ++reads;
    if (kind == 'W') ++writes;
    if (kind == 'F') ++flushes;
    if (kind == cut_kind && ++cut_seen == cut_at) { factory_stop(); return true; }
    return false;
}
static BlockAccessToken factory_ticket(vfs_node_t selected, uint64_t offset, size_t bytes, bool is_flush)
{
    observe_factory_io(selected);
    assert(offset <= selected->size && bytes <= selected->size - offset);
    BlockAccessToken ticket;
    int r = is_flush ? block_access_flush_begin(selected->id, selected->generation, &ticket) :
                       block_access_io_begin(selected->id, selected->generation, offset, bytes, &ticket);
    assert(r == 0); return ticket;
}
size_t factory_backend_read(vfs_node_t selected, void *bytes, uint64_t offset, size_t count)
{
    auto ticket = factory_ticket(selected, offset, count, false);
    bool failed = cut('R');
    if (!failed && activation_failure == "activation_read" && activation_written && offset == activation_offset && count == 512)
    { failed = true; factory_stop(); }
    if (!failed) std::memcpy(bytes, storage.data() + offset, count);
    block_access_io_end(ticket); return failed ? count - 1 : count;
}
size_t factory_backend_write(vfs_node_t selected, void *bytes, uint64_t offset, size_t count)
{
    auto ticket = factory_ticket(selected, offset, count, false);
    bool failed = cut('W');
    if (reuse_guard && count == 512 && !std::memcmp(bytes, "EFI PART", 8))
        assert(std::all_of(storage.begin()+prior_binding_offset,storage.begin()+prior_binding_offset+96,
                           [](uint8_t c) { return c == 0; }));
    bool activation = count == 512 && !std::memcmp(bytes, "XJROOT01", 8);
    if (activation)
    {
        activation_written = true; activation_offset = offset;
        if (activation_failure == "activation_write") { failed = true; factory_stop(); }
        if (activation_failure == "activation_flush") std::memcpy(pending_activation,bytes,512);
    }
    if ((!failed || (activation && persisted)) && !(activation && activation_failure == "activation_flush"))
        std::memcpy(storage.data()+offset,bytes,count);
    block_access_io_end(ticket); return failed ? count - 1 : count;
}
int factory_backend_flush(vfs_node_t selected, size_t command, void *)
{
    assert(command == IOBLKSYNC);
    auto ticket = factory_ticket(selected, 0, 0, true);
    bool failed = cut('F');
    if (!failed && activation_written && activation_failure == "activation_flush")
    {
        failed = true; factory_stop();
        if (persisted) std::memcpy(storage.data()+activation_offset,pending_activation,512);
    }
    block_access_io_end(ticket); return failed ? -EIO : 0;
}

static void factory_setup(uint64_t logical_bytes = FactoryBytes)
{
    current=&caller; caller.tid=33001; reaper.tid=33002;
    mutex_create(&fatfs_operate_lock,true); fatfs_initialized=true;
    mutex_create(&operation_lock,true); operation_initialized=true;
    node.size=logical_bytes; node.id=0;
    source_node.id=1; source_node.size=MiB;
    assert(block_access_register_whole(0,logical_bytes,true)==0);
    assert(block_access_register_whole(1,MiB,true)==0);
    node.generation=block_access_generation(0); source_node.generation=block_access_generation(1);
    assert(block_access_publish_device(0,node.generation)==0);
    assert(block_access_publish_device(1,source_node.generation)==0);
    physical_device.size=logical_bytes;
    storage.resize(logical_bytes < 512 * MiB ? logical_bytes : FactoryBytes,0x5a);
    for (unsigned i=0;i<16;++i)
    {
        factory_options.identities.disk[i]=uint8_t(0x10+i);
        factory_options.identities.root[i]=uint8_t(0x30+i);
        factory_options.identities.esp[i]=uint8_t(0x50+i);
        factory_options.filesystem_uuid[i]=uint8_t(0x70+i);
    }
    factory_options.time_seconds=1730000000;factory_options.journal_mib=4;factory_options.esp_bytes=64*MiB;
}
static int factory_build()
{
    return installer_build_ext4_disk(&node,&source_node,&factory_options,input.data(),input.size(),&factory_status);
}
static void factory_clean()
{
    assert(live.empty() && !contexts && !format_contexts && node.refcount==1 && source_node.refcount==1);
    assert(!operation_depth && !operation_lock.owner && !fatfs_depth && !fatfs_operate_lock.owner);
    assert(!caller.ime_storage_depth && !fallback_allocations);
    for (unsigned i=0;i<10;++i) assert(!esp_contexts[i] && !drive_number_mapping[i] && !drive_leases[i]);
    BlockExtent whole;BlockAccessToken token;
    assert(block_access_resolve_node(&node,&whole)==0 && block_access_claim(whole,true,&token)==0);
    assert(block_access_release(token)==0);
}
static void factory_quarantine()
{
    assert(factory_status.error && factory_status.quarantined && !factory_status.complete);
    assert(contexts && live.count(contexts) && node.refcount>=2 && source_node.refcount==2);
    assert(!caller.ime_storage_depth && !fatfs_depth && !operation_depth);
    assert(!fatfs_operate_lock.owner && !operation_lock.owner);
    assert(block_access_release(contexts->lease)==-EIO);
    if (factory_stopped) assert(requests()==factory_stop_requests);
    auto original = factory_status;
    unsigned before=requests();assert(factory_build()==-EIO && requests()==before);
    factory_status = original;
}
static void factory_save(const std::string &work,const std::string &tag)
{
    assert(contexts || factory_status.complete);
    xjinstaller::DiskLayoutOptions options;
    options.disk_bytes=node.size;options.filesystem=factory_options.filesystem;options.esp_bytes=factory_options.esp_bytes;options.identities=factory_options.identities;
    xjinstaller::DiskLayout layout;
    assert(xjinstaller::disk_layout_plan(options,layout)==0);
    auto export_file=[&](const std::string &suffix,uint64_t offset,uint64_t count)
    {
        std::ofstream f(work+"/"+tag+"-"+suffix,std::ios::binary);
        f.write(reinterpret_cast<const char *>(storage.data()+offset),count);assert(f.good());
    };
    export_file("root.img",layout.root_first_lba*512,(layout.root_last_lba-layout.root_first_lba+1)*512);
    export_file("esp.img",layout.esp_first_lba*512,factory_options.esp_bytes);
    export_file("binding.bin",activation_offset,96);
    assert(activation_offset>=layout.esp_first_lba*512 && activation_offset+512<=(layout.esp_last_lba+1)*512);
    if (factory_status.complete || persisted)
    {
        XJ_ROOT_BINDING binding;
        std::memcpy(binding.bytes,storage.data()+activation_offset,96);
        assert(xj_root_binding_valid(&binding));
    }
    else assert(std::all_of(storage.begin()+activation_offset,storage.begin()+activation_offset+96,[](uint8_t c){return !c;}));
}

int main(int argc,char **argv)
{
    assert(argc>=4);std::string scenario=argv[1],work=argv[2];
    std::ifstream package(argv[3],std::ios::binary);input.assign(std::istreambuf_iterator<char>(package),{});assert(!input.empty());
    factory_setup(scenario=="huge_esp" ? 131ULL*1024*MiB :
                  scenario.rfind("fat32", 0) == 0 ? 160 * MiB :
                  scenario.rfind("partition-", 0) == 0 ? 256 * MiB : FactoryBytes);
    if (scenario.rfind("fat32", 0) == 0)
    {
        factory_options.filesystem = 1;
        std::ifstream fat_package(work + "/fat32.pak", std::ios::binary);
        input.assign(std::istreambuf_iterator<char>(fat_package), {});
    }
    unsigned source_preflight_reads = 0;
    if (scenario.rfind("fat32-stream-", 0) == 0)
    {
        source_data = input;
        std::ifstream metadata(work + "/fat32-indexed.pak", std::ios::binary);
        input.assign(std::istreambuf_iterator<char>(metadata), {});
        factory_options.source_reader = {factory_source_read, &source_data, source_data.size()};
        xjpak2::HeaderInfo header; xjpak2::Limits limits; xjpak2::Plan plan;
        assert(!xjpak2::inspect_header(input.data(), input.size(), limits, header));
        std::vector<xjpak2::Record> records(header.record_count);
        assert(!xjpak2::validate_indexed(input.data(), input.size(), limits,
                                       {records.data(), records.size()}, plan, factory_options.source_reader));
        for (const auto &record : records)
            if (record.payload_external)
                source_preflight_reads += unsigned((record.payload.size + 131071) / 131072);
        if (scenario == "fat32-stream-preflight-error") source_failure = 1;
        if (scenario == "fat32-stream-preflight-corrupt") source_corruption = 1;
        if (scenario == "fat32-stream-copy-error") source_failure = source_preflight_reads + 1;
        if (scenario == "fat32-stream-copy-corrupt") source_corruption = source_preflight_reads + 1;
        assert(!source_reads);
    }
    if (scenario == "partition-fresh" || scenario == "partition-reuse" || scenario == "partition-stale" ||
        scenario == "partition-boot-entry-failure")
    {
        // The fixture initializes metadata without issuing installer callbacks.
        // The coordinator itself still runs all native children and readback.
        auto selected = std::make_unique<xjinstaller::PartitionInstall>();
        using namespace xjinstaller::partition;
        assert(!initialize(node.size, factory_options.identities.disk, selected->before));
        unsigned root = 0, foreign = 0;
        uint8_t foreign_guid[16] = {0x91, 0x82};
        assert(!create(selected->before, 2048, 192 * 2048, factory_options.identities.root,
                       Filesystem::Ext4, false, root));
        assert(!create(selected->before, 200 * 2048, 40 * 2048, foreign_guid,
                       Filesystem::Ntfs, false, foreign));
        selected->after = selected->before;
        selected->root_number = root; selected->esp_node = &node;
        assert(!split_for_install(selected->after, root, factory_options.identities.esp, selected->esp_number));
        std::memcpy(storage.data(), selected->before.mbr, 512);
        std::memcpy(storage.data() + 512, selected->before.primary, 512);
        std::memcpy(storage.data() + 1024, selected->before.entries, 16384);
        std::memcpy(storage.data() + node.size - 512, selected->before.backup, 512);
        std::memcpy(storage.data() + selected->before.backup_lba * 512, selected->before.entries, 16384);
        factory_options.partition = selected.get();
        if (scenario == "partition-stale")
        {
            selected->before.mbr[10] ^= 1;
            assert(factory_build() == -ESTALE && !writes && !activation_written);
        }
        else
        {
            if (scenario == "partition-boot-entry-failure") boot_entry_failure = -ENOSPC;
            int result = factory_build();
            if (boot_entry_failure)
            {
                assert(result == -ENOSPC && factory_status.activation_durable &&
                       factory_status.boot_registration_error == -ENOSPC && factory_status.quarantined);
            }
            else
            {
                assert(!result && factory_status.complete && factory_status.activation_durable);
                factory_clean();
                if (scenario == "partition-reuse")
                {
                    selected->before = selected->after;
                    selected->esp_before = selected->before;
                    selected->reuse_esp = true;
                    factory_options.filesystem_uuid[0] ^= 0x31;
                    reads = writes = flushes = 0;
                    activation_written = false;
                    assert(!factory_build() && factory_status.complete && factory_status.activation_durable);
                    factory_clean();
                }
                auto save_range = [&](const std::string &suffix, uint64_t offset, size_t bytes)
                {
                    save(work, (scenario + suffix).c_str(), storage.data() + offset, bytes);
                };
                Entry root_entry{}, esp_entry{};
                assert(!entry(selected->after, selected->root_number, root_entry));
                assert(!entry(selected->after, selected->esp_number, esp_entry));
                save_range("-root.img", root_entry.first * 512, (root_entry.last - root_entry.first + 1) * 512);
                save_range("-esp.img", esp_entry.first * 512, (esp_entry.last - esp_entry.first + 1) * 512);
                save_range("-binding.bin", activation_offset, 96);
            }
        }
        assert(std::all_of(storage.begin() + 200 * ::MiB, storage.begin() + 240 * ::MiB,
                           [](uint8_t value) { return value == 0x5a; }));
        assert(!std::memcmp(storage.data() + 1024 + (foreign - 1) * 128,
                            selected->after.entries + (foreign - 1) * 128, 128));
        if (factory_status.quarantined) selected.release();
    }
    else     if (scenario=="success" || scenario=="fat32-success" || scenario=="fat32-stream-success")
    {
        assert(factory_build()==0 && factory_status.complete && factory_status.activation_durable);
        factory_clean();factory_save(work,scenario);
    }
    else if (scenario.rfind("fat32-stream-", 0) == 0)
    {
        int result = factory_build();
        assert(result == (source_failure ? -EIO : -EUCLEAN));
        assert(factory_status.quarantined && !factory_status.activation_attempted && !activation_written);
        if (scenario.find("preflight") != std::string::npos)
        {
            assert(!requests() && !factory_status.io_started);
            assert(std::all_of(storage.begin(),storage.end(),[](uint8_t c) { return c == 0x5a; }));
        }
        else assert(requests() && factory_status.io_started && source_reads == source_preflight_reads + 1);
        if (source_stopped) assert(requests() == source_stop_requests);
    }
    else if (scenario == "fat32-refuse")
    {
        for (const char *name : {"fat32-collision.pak", "fat32-invalid.pak"})
        {
            std::ifstream bad(work + "/" + name, std::ios::binary);
            input.assign(std::istreambuf_iterator<char>(bad), {});
            int result = factory_build();
            assert((result == -EEXIST || result == -EOPNOTSUPP) && !requests());
            factory_clean();
        }
    }
    else if (scenario=="preflight")
    {
        auto expect=[&](int error){assert(factory_build()==error && !requests());factory_clean();};
        input.back()^=1;expect(-EINVAL);input.back()^=1;
        std::vector<uint8_t> good=input;
        std::ifstream missing(work+"/missing-required.pak",std::ios::binary);
        input.assign(std::istreambuf_iterator<char>(missing),{});assert(!input.empty());expect(-ENOEXEC);input=good;
        std::memset(factory_options.filesystem_uuid,0,16);expect(-EINVAL);
        for (unsigned i=0;i<16;++i)factory_options.filesystem_uuid[i]=uint8_t(0x70+i);
        source_node.id=0;source_node.generation=node.generation;expect(-EBUSY);
        source_node.id=1;source_node.generation=block_access_generation(1);
        ++source_node.generation;expect(-ENODEV);--source_node.generation;
        node.refcount=uint32_t(-1);assert(factory_build()==-EOVERFLOW && !requests());node.refcount=1;factory_clean();
        source_node.refcount=uint32_t(-1);assert(factory_build()==-EOVERFLOW && !requests());source_node.refcount=1;factory_clean();
        assert(installer_build_ext4_disk(reinterpret_cast<vfs_node_t>(input.data()),&source_node,&factory_options,
                   input.data(),input.size(),&factory_status)==-EINVAL && !requests());
        assert(installer_build_ext4_disk(&node,reinterpret_cast<vfs_node_t>(input.data()),&factory_options,
                   input.data(),input.size(),&factory_status)==-EINVAL && !requests());
        assert(installer_build_ext4_disk(&node,&source_node,&factory_options,input.data(),input.size(),
                   reinterpret_cast<xjinstaller::FactoryStatus *>(input.data()))==-EINVAL && !requests());
        assert(input==good);factory_clean();
    }
    else if (scenario=="huge_esp")
    {
        factory_options.esp_bytes=129ULL*1024*MiB;
        assert(factory_build()==-EINVAL && !requests());factory_clean();
    }
    else if (scenario=="allocation")
    {
        for (unsigned i=1;i<=13;++i)
        { allocations=0;failed_allocation=i;assert(factory_build()==-ENOMEM && !requests());factory_clean(); }
    }
    else if (scenario=="late_builder_allocation")
    {
        // The first builder allocation follows factory GPT publication. A
        // resource failure must retain the published factory and never expose
        // a valid root binding or silently retry on the partial target.
        allocations = 0; failed_allocation = 14;
        assert(factory_build() == -ENOMEM && writes && factory_status.io_started);
        assert(!factory_status.activation_attempted && !factory_status.activation_durable);
        assert(!activation_written && !activation_offset);
        assert(contexts);
        const auto &layout = contexts->layout;
        assert(std::all_of(storage.begin() + layout.esp_first_lba * 512,
                           storage.begin() + (layout.esp_last_lba + 1) * 512,
                           [](uint8_t byte) { return byte == 0; }));
        factory_quarantine();
    }
    else if (scenario=="readiness")
    {
        auto expect=[&](int error){assert(factory_build()==error && !requests() && !allocations);factory_clean();};
        operation_initialized=false;expect(-ENODEV);operation_initialized=true;
        operation_poisoned=true;expect(-EIO);operation_poisoned=false;
        operations_finished=true;expect(-EIO);operations_finished=false;
        fatfs_initialized=false;expect(-ENODEV);fatfs_initialized=true;
        fatfs_poisoned=true;expect(-EIO);fatfs_poisoned=false;
        caller.ime_storage_depth=1;assert(factory_build()==-EBUSY && !requests());caller.ime_storage_depth=0;
        factory_clean();
    }
    else if (scenario=="reuse_cut")
    {
        assert(factory_build()==0 && factory_status.complete);factory_clean();
        prior_binding_offset=activation_offset;
        reuse_guard=true;activation_written=false;activation_offset=0;
        reads=writes=flushes=allocations=frees=close_calls=0;
        activation_failure="activation_write";persisted=false;
        assert(factory_build()==-EIO && factory_stopped && factory_status.activation_attempted);
        factory_quarantine();factory_save(work,"reuse_cut-0");
    }
    else if (scenario=="io_error")
    {
        assert(argc==6);cut_kind=argv[4][0];cut_at=unsigned(std::stoul(argv[5]));
        assert(factory_build()==-EIO && factory_stopped && factory_status.io_failed);factory_quarantine();
    }
    else
    {
        assert(argc==5);activation_failure=scenario;persisted=std::stoi(argv[4])!=0;
        assert(factory_build()==-EIO && factory_stopped && factory_status.activation_attempted &&
               !factory_status.activation_durable && factory_status.io_failed);
        factory_quarantine();factory_save(work,scenario+"-"+argv[4]);
    }
    std::printf("PASS actual factory %s R=%u W=%u F=%u live=%zu phase=%u activated=%d\n",scenario.c_str(),reads,writes,flushes,
                live.size(),unsigned(factory_status.phase),int(factory_status.activation_durable));
    return 0;
}
