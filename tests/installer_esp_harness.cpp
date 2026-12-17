// SPDX-License-Identifier: Apache-2.0
// Actual native private FatFs session and real registry/mutex; host device seams.
#include <block_access.h>
#include <installer/esp.h>
#include <fs/fatfs/ff.h>
#include <fs/fatfs/private.h>
#include <mutex.h>
#include <ioctl.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <vector>

static thread_local tcb_t current;
static thread_local unsigned host_lock_depth, spin_depth;
static std::mutex metadata_lock;
static thread_control_block caller, reaper;
tcb_t get_current_task() { return current; }
bool scheduler_task_referenced(tcb_t task) { return task->referenced.load(std::memory_order_acquire); }
void scheduler_yield() { assert(!spin_depth && !host_lock_depth); std::this_thread::yield(); }
void test_relax() { std::this_thread::yield(); }
void spin_lock(spin_t *) { metadata_lock.lock(); ++spin_depth; }
void spin_unlock(spin_t *) { assert(spin_depth == 1); --spin_depth; metadata_lock.unlock(); }
#include "block_access_host.inc"

static constexpr uint64_t MiB = 1024 * 1024, DiskBytes = 80 * MiB, Begin = 8 * MiB, VolumeBytes = 64 * MiB;
static vfs_node node;
vfs_node_t drive_number_mapping[10];
static BlockAccessToken drive_leases[10];
static std::vector<uint8_t> storage, loader, kernel;
static bool scheduler_enabled = true, interrupts_enabled = true, denied, oom, normal_cache;
static unsigned reads, writes, flushes, fallback_allocations, allocations, frees, close_calls;
static unsigned fault_number, fault_seen, abandon_backend, sync_count, file_close_count, dir_close_count;
static char fault_kind;
static std::string late_operation, postpin_fault;
static bool stopped, reenter_requested, reentered;
static void try_reentry();
static unsigned stopped_at;
static std::unordered_set<void *> live;
static int last_error;
struct device_t { unsigned type = 0; size_t sector_size = 512, vdiskid = 0, size = DiskBytes; } physical_device;
constexpr unsigned DEVICE_BLOCK = 0;
static device_t *get_device(size_t id) { return id == 0 ? &physical_device : nullptr; }

static unsigned requests() { return reads + writes + flushes; }
static void stop() { assert(!stopped); stopped = true; stopped_at = requests(); }
[[noreturn]] static void discard_thread() { syscall(SYS_exit, 0); std::abort(); }
static bool inject(char kind)
{
    assert(!spin_depth && !host_lock_depth && !stopped);
    if (kind == 'R') ++reads;
    if (kind == 'W') ++writes;
    if (kind == 'F') ++flushes;
    if (kind == fault_kind && ++fault_seen == fault_number) { stop(); return true; }
    return false;
}
int block_access_resolve_node(vfs_node_t selected, BlockExtent *extent)
{
    return block_access_resolve(selected->id, selected->generation, extent);
}
static bool scheduler_is_enabled() { return scheduler_enabled; }
static uint64_t get_rflags() { return interrupts_enabled ? (1ULL << 9) : 0; }
static bool vfs_check_access(vfs_node_t, const char *, int) { return !denied; }
static int vfs_last_error() { return denied ? EACCES : last_error; }
static void permissions_set_file_error(int error) { last_error = error; }
static void vfs_child_lock() { assert(!spin_depth); ++spin_depth; }
static void vfs_child_unlock()
{
    assert(spin_depth == 1); --spin_depth;
    if (node.refcount == 2)
    {
        if (postpin_fault == "death") caller.status = DEATH;
        if (postpin_fault == "geometry") physical_device.sector_size = 4096;
    }
}
static int vfs_close(vfs_node_t selected) { assert(selected == &node && node.refcount > 1); --node.refcount; ++close_calls; return 0; }
void write_serial_fmt(const char *, ...) {}
bool ahci_is_qemu_environment() { return true; }
uint64_t alloc_frames(size_t pages) { return uintptr_t(std::aligned_alloc(4096, pages * 4096)); }
void *phys_to_virt(uint64_t pointer) { return reinterpret_cast<void *>(uintptr_t(pointer)); }

size_t vfs_read(vfs_node_t selected, void *output, uint64_t offset, size_t bytes)
{
    assert(selected == &node && offset <= storage.size() && bytes <= storage.size() - offset);
    if (!normal_cache) assert(offset >= Begin && offset + bytes <= Begin + VolumeBytes);
    BlockAccessToken ticket;
    assert(block_access_io_begin(node.id, node.generation, offset, bytes, &ticket) == 0);
    try_reentry();
    bool failed = inject('R');
    if (!failed) std::memcpy(output, storage.data() + offset, bytes);
    block_access_io_end(ticket);
    return failed ? bytes - 1 : bytes;
}
size_t vfs_write(vfs_node_t selected, void *input, uint64_t offset, size_t bytes)
{
    assert(selected == &node && offset >= Begin && offset + bytes <= Begin + VolumeBytes);
    BlockAccessToken ticket;
    assert(block_access_io_begin(node.id, node.generation, offset, bytes, &ticket) == 0);
    try_reentry();
    bool failed = inject('W');
    if (!failed) std::memcpy(storage.data() + offset, input, bytes);
    block_access_io_end(ticket);
    return failed ? bytes - 1 : bytes;
}
int vfs_ioctl(vfs_node_t selected, size_t command, void *)
{
    assert(selected == &node && command == IOBLKSYNC);
    if (abandon_backend == 1) discard_thread();
    BlockAccessToken ticket;
    assert(block_access_flush_begin(node.id, node.generation, &ticket) == 0);
    if (abandon_backend == 2) discard_thread();
    bool failed = inject('F');
    block_access_io_end(ticket);
    return failed ? -EIO : 0;
}

static int alloc_number()
{
    for (unsigned i = 0; i < 10; ++i) if (!drive_number_mapping[i]) return int(i);
    return -1;
}
vfs_node_t fatfs_get_node_by_number(int number)
{
    return number >= 0 && number < 10 ? drive_number_mapping[number] : nullptr;
}
static void *observe_calloc(size_t count, size_t bytes)
{
    assert(!spin_depth && !host_lock_depth && !requests());
    ++allocations;
    if (oom) return nullptr;
    void *pointer = std::calloc(count, bytes);
    assert(pointer && live.insert(pointer).second);
    return pointer;
}
static void observe_free(void *pointer)
{
    assert(!spin_depth && !host_lock_depth);
    if (pointer) { assert(live.erase(pointer) == 1); ++frees; }
    std::free(pointer);
}
extern "C" void *esp_observe_malloc(size_t bytes) noexcept { ++fallback_allocations; return std::malloc(bytes); }
extern "C" void esp_observe_free(void *pointer) noexcept { std::free(pointer); }

#include "fat_guard.inc"
#define calloc observe_calloc
#define free observe_free
static bool get_identifier_random_bytes(void *out, size_t bytes)
{
    memset(out, 0x4b, bytes);
    return true;
}
#include "esp_production.inc"
#undef calloc
#undef free

extern "C" FRESULT __real_f_sync(FIL *);
extern "C" FRESULT __real_f_close(FIL *);
extern "C" FRESULT __real_f_closedir(DIR *);
extern "C" FRESULT __real_f_mount(FATFS *, const TCHAR *, byte);
extern "C" FRESULT __real_f_write(FIL *, const void *, uint, uint *);
extern "C" FRESULT __real_f_read(FIL *, void *, uint, uint *);
extern "C" FRESULT __wrap_f_sync(FIL *file)
{
    ++sync_count;
    if (late_operation == "sync" || (late_operation == "last_sync" && sync_count == 3))
    { stop(); return FR_DISK_ERR; }
    return __real_f_sync(file);
}
extern "C" FRESULT __wrap_f_close(FIL *file)
{
    ++file_close_count;
    if (late_operation == "close" || (late_operation == "last_close" && file_close_count == 7))
    { stop(); return FR_DISK_ERR; }
    return __real_f_close(file);
}
extern "C" FRESULT __wrap_f_closedir(DIR *directory)
{
    ++dir_close_count;
    if (late_operation == "closedir" || (late_operation == "last_closedir" && dir_close_count == 5))
    { stop(); return FR_DISK_ERR; }
    return __real_f_closedir(directory);
}
extern "C" FRESULT __wrap_f_mount(FATFS *fs, const TCHAR *path, byte immediate)
{
    if (!fs && late_operation == "unmount") { stop(); return FR_DISK_ERR; }
    return __real_f_mount(fs, path, immediate);
}
extern "C" FRESULT __wrap_f_write(FIL *file, const void *bytes, uint count, uint *done)
{
    if (late_operation == "short_write") { *done = count - 1; stop(); return FR_OK; }
    return __real_f_write(file, bytes, count, done);
}
extern "C" FRESULT __wrap_f_read(FIL *file, void *bytes, uint count, uint *done)
{
    if (late_operation == "short_read") { *done = count - 1; stop(); return FR_OK; }
    return __real_f_read(file, bytes, count, done);
}

static BlockAccessWindow selected;
static xjinstaller::EspPayload payload;
static xjinstaller::EspBuildStatus result;
static void setup(bool flush_supported)
{
    current = &caller;
    caller.tid = 12001;
    reaper.tid = 12002;
    mutex_create(&fatfs_operate_lock, true);
    fatfs_initialized = true;
    node.size = DiskBytes;
    assert(block_access_register_whole(0, DiskBytes, flush_supported) == 0);
    node.generation = block_access_generation(0);
    assert(block_access_publish_device(0, node.generation) == 0);
    selected.node = &node;
    assert(block_access_resolve_node(&node, &selected.whole) == 0);
    selected.offset = Begin;
    selected.bytes = VolumeBytes;
    assert(block_access_claim(selected.whole, true, &selected.lease) == 0);
    storage.resize(DiskBytes, 0x5a);
    std::fill(storage.begin() + Begin, storage.begin() + Begin + VolumeBytes, 0xa5);
    loader.resize(12345); kernel.resize(250001);
    for (size_t i = 0; i < loader.size(); ++i) loader[i] = uint8_t(i * 23 + 9);
    for (size_t i = 0; i < kernel.size(); ++i) kernel[i] = uint8_t(i * 79 + 37);
    payload = {loader.data(), loader.size(), kernel.data(), kernel.size()};
}
static void boundary()
{
    assert(std::all_of(storage.begin(), storage.begin() + Begin, [](uint8_t c) { return c == 0x5a; }));
    assert(std::all_of(storage.begin() + Begin + VolumeBytes, storage.end(), [](uint8_t c) { return c == 0x5a; }));
}
static int build() { return fatfs_build_esp_window(&selected, &payload, &result); }
static void try_reentry()
{
    if (!reenter_requested || reentered || !esp_active_allocator) return;
    EspContext *outer = esp_active_allocator;
    unsigned used = 0;
    for (unsigned i = 0; i < 4; ++i) if (outer->scratch_used[i]) used |= 1U << i;
    if (!used) return;
    reentered = true;
    unsigned io = requests(), allocated = allocations, refs = node.refcount, privilege = caller.ime_storage_depth;
    xjinstaller::EspBuildStatus nested;
    assert(fatfs_build_esp_window(&selected, &payload, &nested) == -EBUSY);
    assert(requests() == io && allocations == allocated && node.refcount == refs);
    assert(caller.ime_storage_depth == privilege && esp_active_allocator == outer);
    for (unsigned i = 0; i < 4; ++i) assert(outer->scratch_used[i] == bool(used & (1U << i)));
    for (unsigned i = 1; i < 10; ++i) assert(!esp_contexts[i] && !drive_number_mapping[i]);
    assert(block_access_validate_owned_exclusive(selected.lease, selected.whole, Begin, VolumeBytes) == 0);
}
static void parent_still_owned()
{
    BlockExtent actual;
    assert(block_access_resolve_node(&node, &actual) == 0);
    assert(block_access_validate_owned_exclusive(selected.lease, actual, Begin, VolumeBytes) == 0);
    BlockAccessToken alias;
    assert(block_access_claim(actual, true, &alias) == -EBUSY);
}
static void clean()
{
    assert(!fatfs_depth && !fatfs_operate_lock.owner && !caller.ime_storage_depth);
    assert(live.empty() && node.refcount == 1 && !fallback_allocations);
    for (unsigned i = 0; i < 10; ++i) assert(!drive_number_mapping[i] && !esp_contexts[i] && !drive_leases[i]);
    parent_still_owned();
}
static void quarantined()
{
    assert(result.quarantined && !result.complete && result.io_started);
    assert(node.refcount == 2 && live.size() == 1 && !frees && !close_calls && !fallback_allocations);
    assert(esp_contexts[0] && drive_number_mapping[0] == &node && drive_leases[0] == selected.lease);
    assert(block_access_release(selected.lease) == -EIO);
    if (stopped) assert(requests() == stopped_at);
    unsigned before = requests();
    uint8_t bytes[512];
    assert(disk_read(0, bytes, 0, 1) != RES_OK && disk_write(0, bytes, 0, 1) != RES_OK);
    assert(disk_ioctl(0, CTRL_SYNC, nullptr) != RES_OK && requests() == before);
    assert(build() == -EIO && requests() == before && live.size() == 1 && node.refcount == 2);
    boundary();
}
static void save(const std::string &work, const std::string &name, const uint8_t *bytes, size_t count)
{
    std::ofstream out(work + "/" + name, std::ios::binary);
    out.write(reinterpret_cast<const char *>(bytes), count);
    assert(out.good());
}
int main(int argc, char **argv)
{
    assert(argc >= 3);
    std::string scenario = argv[1], work = argv[2];
    setup(scenario != "unknown_flush");
    if (scenario == "format_exfat")
    {
        assert(!fatfs_format_window(&selected, 3, &result) && result.complete && !result.quarantined);
        clean(); boundary();
        save(work, "exfat.img", storage.data() + Begin, VolumeBytes);
        assert(!block_access_release(selected.lease));
    }
    else     if (scenario == "vendor_fresh" || scenario == "vendor_reuse")
    {
        bool reuse = scenario == "vendor_reuse";
        if (reuse)
        {
            std::ifstream input(work + "/vendor.img", std::ios::binary);
            input.read(reinterpret_cast<char *>(storage.data() + Begin), VolumeBytes);
            assert(input.good());
            loader[17] ^= 0x71; kernel[503] ^= 0x62;
        }
        assert(fatfs_install_esp_window(&selected, &payload, reuse, &result) == 0 && result.complete);
        XJ_ROOT_BINDING binding{};
        memcpy(binding.bytes, "XJROOT01", 8); binding.bytes[8] = 1; binding.bytes[12] = 96;
        for (unsigned i = 16; i < 80; ++i) binding.bytes[i] = uint8_t(i);
        for (unsigned i = 0; i < 8; ++i) binding.bytes[80 + i] = uint8_t(kernel.size() >> (8 * i));
        uint32_t crc = xj_root_binding_crc32c(kernel.data(), kernel.size());
        for (unsigned i = 0; i < 4; ++i) binding.bytes[88 + i] = uint8_t(crc >> (8 * i));
        crc = xj_root_binding_crc32c(binding.bytes, 92);
        for (unsigned i = 0; i < 4; ++i) binding.bytes[92 + i] = uint8_t(crc >> (8 * i));
        clean();
        reads = writes = flushes = 0;
        xjinstaller::EspPublication publication{};
        xjinstaller::EspBuildStatus verified{};
        assert(!fatfs_verify_installed_esp(&selected, &payload, reuse, &binding, &publication, &verified));
        assert(verified.complete && publication.ready && publication.sector_offset < VolumeBytes);
        assert(!memcmp(publication.sector, binding.bytes, 96));
        clean(); boundary();
        save(work, "vendor.img", storage.data() + Begin, VolumeBytes);
        save(work, "vendor-loader.bin", loader.data(), loader.size());
        save(work, "vendor-kernel.bin", kernel.data(), kernel.size());
        assert(block_access_release(selected.lease) == 0);
    }
    else     if (scenario == "success" || scenario == "reentry")
    {
        reenter_requested = scenario == "reentry";
        // Deliberately keep an old read-ahead hit in the reusable slot.
        drive_number_mapping[0] = &node;
        uint8_t cached[512]; normal_cache = true;
        assert(disk_read(0, cached, 0, 1) == RES_OK && cached[0] == 0x5a);
        drive_number_mapping[0] = nullptr; normal_cache = false;
        reads = writes = flushes = 0;
        assert(build() == 0 && result.complete && !result.quarantined && !result.io_failed);
        assert(result.written_bytes == loader.size() + kernel.size() + 96);
        assert(result.verified_bytes == loader.size() + kernel.size() + 192);
        clean(); boundary();
        assert(!reenter_requested || reentered);
        if (scenario == "success")
        {
            save(work, "esp.img", storage.data() + Begin, VolumeBytes);
            save(work, "loader.bin", loader.data(), loader.size());
            save(work, "kernel.bin", kernel.data(), kernel.size());
        }
        normal_cache = true; storage[0] = 0x3c; drive_number_mapping[0] = &node;
        assert(disk_read(0, cached, 0, 1) == RES_OK && cached[0] == 0x3c);
        drive_number_mapping[0] = nullptr; normal_cache = false;
        assert(block_access_release(selected.lease) == 0);
        void *ordinary = ff_memalloc(17);
        assert(ordinary && fallback_allocations == 1);
        ff_memfree(ordinary);
    }
    else if (scenario == "plan")
    {
        using namespace xjinstaller;
        EspRequirements plan{11, 22, 33};
        auto bad = [&](uint64_t bytes, const EspPayload &files, int error)
        {
            EspRequirements before = plan;
            assert(esp_plan(bytes, files, plan) == error && !requests() && !allocations);
            assert(plan.sectors == before.sectors && plan.metadata_sectors == before.metadata_sectors &&
                   plan.data_sectors == before.data_sectors);
        };
        assert(esp_plan(EspMinimumBytes, payload, plan) == 0);
        assert(plan.sectors == EspMinimumBytes / 512 && plan.data_sectors == 25 + 489 + 6);
        bad(0, payload, -EINVAL);
        bad(EspMinimumBytes - 512, payload, -EINVAL);
        bad(EspMinimumBytes + 1, payload, -EINVAL);
        assert(esp_plan(EspMaximumSectors * 512, payload, plan) == 0);
        bad((EspMaximumSectors + 1) * 512, payload, -EINVAL);
        bad(uint64_t(-1), payload, -EINVAL);
        EspPayload files = payload;
        files.loader = nullptr; bad(EspMinimumBytes, files, -EINVAL);
        files = payload; files.loader_bytes = 0; bad(EspMinimumBytes, files, -EINVAL);
        files = payload; files.kernel_bytes = 0x100000000ULL; bad(EspMinimumBytes, files, -EINVAL);
        files = payload; files.kernel = reinterpret_cast<void *>(uintptr_t(-16)); files.kernel_bytes = 32;
        bad(EspMinimumBytes, files, -EINVAL);
        assert(esp_plan(EspMinimumBytes, payload, plan) == 0);
        uint64_t available = plan.sectors - plan.metadata_sectors;
        files = {reinterpret_cast<void *>(uintptr_t(0x100000)), 1,
                 reinterpret_cast<void *>(uintptr_t(0x10000000)), size_t((available - 7) * 512)};
        assert(files.kernel_bytes > EspMinimumBytes / 2);
        assert(esp_plan(EspMinimumBytes, files, plan) == 0 &&
               plan.data_sectors + plan.metadata_sectors == plan.sectors);
        files.kernel_bytes += 512; bad(EspMinimumBytes, files, -ENOSPC);
        files = payload; files.kernel = &plan; files.kernel_bytes = sizeof(plan);
        bad(EspMinimumBytes, files, -EINVAL);
        clean();
    }
    else if (scenario == "factory_not_ready" || scenario == "factory_poisoned")
    {
        if (scenario == "factory_not_ready") fatfs_initialized = false;
        else fatfs_poisoned = true;
        int error = scenario == "factory_not_ready" ? -ENODEV : -EIO;
        assert(fatfs_factory_ready() == error && build() == error && !requests() && !allocations);
        clean();
    }
    else if (scenario == "refusals")
    {
        auto expect = [&](int code) { assert(build() == code && !requests()); clean(); };
        selected.offset++; expect(-EINVAL); selected.offset--;
        selected.bytes -= MiB * 33; expect(-EINVAL); selected.bytes += MiB * 33;
        ++selected.whole.generation; expect(-ENODEV); --selected.whole.generation;
        denied = true; expect(-EACCES); denied = false;
        scheduler_enabled = false; expect(-EWOULDBLOCK); scheduler_enabled = true;
        interrupts_enabled = false; expect(-EWOULDBLOCK); interrupts_enabled = true;
        physical_device.sector_size = 4096; expect(-EOPNOTSUPP); physical_device.sector_size = 512;
        physical_device.size--; expect(-ENODEV); physical_device.size++;
        physical_device.vdiskid++; expect(-ENODEV); physical_device.vdiskid--;
        payload.kernel_bytes = 63 * MiB; expect(-ENOSPC); payload.kernel_bytes = kernel.size();
        auto original = loader;
        assert(fatfs_build_esp_window(&selected, &payload,
               reinterpret_cast<xjinstaller::EspBuildStatus *>(loader.data())) == -EINVAL && !requests());
        assert(original == loader); clean();
    }
    else if (scenario == "allocation")
    {
        oom = true; assert(build() == -ENOMEM && !requests()); oom = false; clean();
        node.refcount = uint32_t(-1); assert(build() == -EOVERFLOW && !requests()); node.refcount = 1; clean();
    }
    else if (scenario == "unknown_flush")
    {
        assert(build() == -EOPNOTSUPP && !requests()); clean();
    }
    else if (scenario == "slots")
    {
        for (auto &slot : drive_number_mapping) slot = &node;
        assert(build() == -ENOSPC && !requests() && live.empty());
        for (auto &slot : drive_number_mapping) slot = nullptr;
        clean();
    }
    else if (scenario == "recursive_guard")
    {
        assert(fatfs_lock());
        assert(fatfs_factory_ready() == -EBUSY);
        assert(build() == -EBUSY && !requests() && !allocations && !esp_active_allocator);
        assert(fatfs_depth == 1 && caller.ime_storage_depth == 1);
        fatfs_unlock(); clean();
    }
    else if (scenario == "postpin_death" || scenario == "postpin_geometry")
    {
        postpin_fault = scenario == "postpin_death" ? "death" : "geometry";
        assert(build() == (postpin_fault == "death" ? -EIO : -EOPNOTSUPP));
        assert(!requests() && !result.io_started && result.quarantined && !result.complete);
        assert(result.phase == xjinstaller::EspBuildPhase::Published);
        assert(live.size() == 1 && node.refcount == 2 && !frees && !close_calls);
        assert(esp_contexts[0] && drive_number_mapping[0] == &node && drive_leases[0] == selected.lease);
        assert(block_access_release(selected.lease) == -EIO);
        caller.status = RUNNING;
        assert(build() == -EIO && !requests() && live.size() == 1 && node.refcount == 2);
        boundary();
    }
    else if (scenario == "io_error")
    {
        assert(argc == 5); fault_kind = argv[3][0]; fault_number = unsigned(std::stoul(argv[4]));
        assert(build() == -EIO && stopped && result.io_failed);
        quarantined();
    }
    else if (scenario == "late_error")
    {
        assert(argc == 4); late_operation = argv[3]; assert(build() == -EIO && stopped);
        quarantined();
    }
    else if (scenario == "abandon_before_ticket" || scenario == "abandon_live_ticket")
    {
        abandon_backend = scenario == "abandon_before_ticket" ? 1 : 2;
        caller.referenced = true;
        std::thread worker([] { current = &caller; build(); std::abort(); }); worker.join();
        assert(node.refcount == 2 && live.size() == 1 && fatfs_operate_lock.owner == &caller);
        caller.status = DEATH; caller.referenced = false; current = &reaper;
        block_access_abandon_owner(&caller, caller.tid); fatfs_quiescent_exit();
        assert(!fatfs_operate_lock.owner && !fatfs_depth && fatfs_has_failed());
        assert(block_access_release(selected.lease) == -EIO);
        unsigned before = requests(); assert(build() == -EIO && requests() == before);
        assert(node.refcount == 2 && live.size() == 1 && !frees && !close_calls);
        ++caller.tid; caller.status = RUNNING; current = &caller;
        assert(build() == -EIO && requests() == before);
        boundary();
    }
    else std::abort();
    std::printf("PASS actual native ESP %s R=%u W=%u F=%u\n", scenario.c_str(), reads, writes, flushes);
    return 0;
}
