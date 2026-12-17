// SPDX-License-Identifier: Apache-2.0
// Actual private tmpfs/root implementation with CPU/allocator/bootstrap seams.
#include <cassert>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <unordered_map>
#include <thread>
#include <vector>
#include <installer_mode.h>
#include <installer/context.h>
#include <fs/vfs/tmpfs.h>
#include <task/pcb.h>

static thread_local unsigned held_locks;
static unsigned effects, allocations, fail_at, creates;
static std::unordered_map<void *, size_t> live;
static thread_control_block first_task{1}, second_task{2};
static thread_local tcb_t active_task = &first_task;
static xjpak2::Plan fixture_plan;
static int view_error;
static uint64_t fixture_epoch = 1;
static vfs_node_t global_root = reinterpret_cast<vfs_node_t>(0x12345000);

tcb_t get_current_task() { return active_task; }
void write_serial_fmt(const char *, ...) {}
int create_user_process_from_file(char *, char **, char **) { ++creates; return 73; }
void *task_effective_user() { return nullptr; }
bool permissions_have(unsigned char) { ++effects; return false; }
void host_irq_save(uint64_t *flags) { *flags = 0; ++held_locks; }
void host_irq_restore(uint64_t) { assert(held_locks); --held_locks; }
static void vfs_child_lock() { ++held_locks; }
static void vfs_child_unlock() { assert(held_locks); --held_locks; }
static bool vfs_node_retiring_locked(vfs_node_t) { assert(held_locks); return false; }
static void permissions_set_file_error(int) {}
static void *root_malloc(size_t bytes)
{
    assert(!held_locks);
    if (++allocations == fail_at) return nullptr;
    void *p = std::malloc(bytes);
    if (p) live[p] = bytes;
    return p;
}
static void *root_calloc(size_t count, size_t bytes)
{
    assert(!count || bytes <= SIZE_MAX / count);
    void *p = root_malloc(count * bytes);
    if (p) std::memset(p, 0, count * bytes);
    return p;
}
static void root_free(void *p)
{
    assert(!held_locks);
    if (!p) return;
    assert(live.erase(p) == 1);
    std::free(p);
}
static char *root_strdup(const char *text)
{
    size_t bytes = std::strlen(text) + 1;
    auto *p = static_cast<char *>(root_malloc(bytes));
    if (p) std::memcpy(p, text, bytes);
    return p;
}
static list_t list_alloc(void *data)
{
    auto *cell = static_cast<list_t>(root_malloc(sizeof(*static_cast<list_t>(nullptr))));
    if (cell) *cell = {data, nullptr, nullptr};
    return cell;
}
#define unlikely(value) (value)
#define malloc root_malloc
#define calloc root_calloc
#define free root_free
#define strdup root_strdup
#include "vnode_alloc.inc"
#include "tmpfs_private.inc"
#include "installer_mode_actual.inc"
#undef malloc
#undef calloc
#undef free
#undef strdup

namespace installer
{
int session_root_package_view(xjpak2::Plan *plan, uint64_t *epoch)
{
    *plan = {};
    *epoch = 0;
    if (view_error) return view_error;
    *plan = fixture_plan;
    *epoch = fixture_epoch;
    return 0;
}
}

int tmpfs_private_publish(TmpfsPrivateTree *) { return -EOPNOTSUPP; }
int tmpfs_private_mountpoint(TmpfsPrivateTree *, const char *) { return -EOPNOTSUPP; }

static void unavailable()
{
    assert(!installer_root_is_tmpfs_ready());
    assert(installer_current_boot_config() == nullptr && installer_base_root() == nullptr);
    assert(installer_launch_app_checked() == -ENODEV);
    installer_launch_app();
    assert(!creates && !effects && global_root == reinterpret_cast<vfs_node_t>(0x12345000));
}

static void clean_snapshot(installer::RootStageState state)
{
    installer::RootStageSnapshot snapshot = {};
    assert(installer::root_stage_snapshot(&snapshot) && snapshot.state == state && !snapshot.published);
    unavailable();
}

static std::vector<uint8_t> read_bytes(const char *path)
{
    std::ifstream file(path, std::ios::binary);
    assert(file);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

static void direct_private_cases()
{
    TmpfsPrivateTree tree = {};
    assert(tmpfs_private_begin(&tree, {8, 8}) == 0);
    assert(tmpfs_private_add(&tree, "/dir", true, nullptr, 0, 0700, 3, 4) == 0);
    const uint8_t bytes[] = {0, 0xff, 0x80, 'x'};
    assert(tmpfs_private_add(&tree, "/dir/file", false, bytes, 4, 0000, 7, 9) == 0);
    TmpfsPrivateFile file = {};
    assert(tmpfs_private_file(&tree, "/dir/file", &file) == 0 && file.bytes == 4 && !file.directory &&
           !file.mode && file.uid == 7 && file.gid == 9 && !std::memcmp(file.data, bytes, 4));
    for (const char *bad : {"relative", "//bad", "/dir/../bad", "/dir/./bad", "/dir/", "/bad\\path"})
        assert(tmpfs_private_add(&tree, bad, false, nullptr, 0, 0644, 0, 0) < 0);
    assert(tmpfs_private_add(&tree, "/missing/file", false, nullptr, 0, 0644, 0, 0) == -ENOENT);
    assert(tmpfs_private_add(&tree, "/dir/file", false, nullptr, 0, 0644, 0, 0) == -EEXIST);
    assert(tmpfs_private_add(&tree, "/too-large", false, bytes, 5, 0644, 0, 0) == -ENOSPC);
    assert(tmpfs_private_seal(&tree) == 0 && tmpfs_private_seal(&tree) == -EALREADY);
    assert(tmpfs_private_add(&tree, "/later", false, nullptr, 0, 0644, 0, 0) == -EROFS);
    active_task = &second_task;
    assert(tmpfs_private_discard(&tree) == -EPERM);
    active_task = &first_task;
    ++first_task.tid;
    assert(tmpfs_private_discard(&tree) == -EPERM);
    --first_task.tid;
    assert(tmpfs_private_discard(&tree) == 0 && !tree.state && live.empty());
    assert(tmpfs_private_discard(&tree) == -EINVAL);
}

static void quarantine_case()
{
    TmpfsPrivateTree tree = {};
    assert(tmpfs_private_begin(&tree, {2, 0}) == 0);
    assert(tmpfs_private_add(&tree, "/child", true, nullptr, 0, 0755, 0, 0) == 0);
    // Model an unexpected external reference without adding a publication API.
    auto *state = static_cast<PrivateTree *>(tree.state);
    ++state->root->refcount;
    size_t retained = live.size();
    assert(tmpfs_private_seal(&tree) == -EIO);
    TmpfsPrivateSnapshot snapshot = {};
    assert(tmpfs_private_snapshot(&tree, &snapshot) == 0 && snapshot.quarantined && !snapshot.sealed);
    assert(tmpfs_private_discard(&tree) == -EIO && live.size() == retained && tree.state == state);
    assert(tmpfs_private_add(&tree, "/blocked", true, nullptr, 0, 0755, 0, 0) == -EIO);
    // This separate process models retention until reboot, not leaked normal
    // rollback or a supported recovery path that clears the quarantine flag.
    std::puts("private-root quarantine retained the complete unpublished tree until reboot");
}

int main(int argc, char **argv)
{
    assert(installer::root_memory_limit == (256ULL << 20));
    assert(installer::root_memory_budget(0) == 0);
    assert(installer::root_memory_budget(8) == 4096);
    assert(installer::root_memory_budget((1ULL << 30) / 4096) == (128ULL << 20));
    assert(installer::root_memory_budget((2ULL << 30) / 4096) == (256ULL << 20));
    assert(installer::root_memory_budget(UINT64_MAX) == (256ULL << 20));
    assert(installer::root_memory_fits(160, 74485624));
    assert(!installer::root_memory_fits(160, 74485624, installer::root_memory_budget((512ULL << 20) / 4096)));
    constexpr uint64_t maximum_data = (256ULL << 20) - 4096 - 2 * 1024;
    assert(installer::root_memory_fits(2, maximum_data));
    assert(!installer::root_memory_fits(2, maximum_data + 1));
    assert(!installer::root_memory_fits(UINT64_MAX, 0));
    assert(!installer::root_memory_fits(1, UINT64_MAX));
    assert(!installer::root_memory_fits(1, 0, 4096));
    assert(installer::root_memory_fits(1, 0, 5120));
    assert(argc == 2 || argc == 3);
    if (argc == 3) { quarantine_case(); return 0; }
    auto bytes = read_bytes(argv[1]);
    xjpak2::HeaderInfo header;
    assert(xjpak2::inspect_header(bytes.data(), bytes.size(), {}, header) == 0);
    std::vector<xjpak2::Record> records(header.record_count);
    assert(xjpak2::validate(bytes.data(), bytes.size(), {}, {records.data(), records.size()}, fixture_plan) == 0);
    assert(fixture_plan.legacy_v1);
    unavailable();
    BOOT_CONFIG raw = {};
    assert(installer_prepare_root(raw) == -EOPNOTSUPP && live.empty());
    view_error = -ENODEV;
    allocations = 0;
    assert(installer::root_prepare_private() == -ENODEV && !allocations && live.empty());
    clean_snapshot(installer::RootStageState::empty);
    view_error = 0;
    auto original = fixture_plan;
    view_error = -ENOMEM; // Session's RAM-derived budget rejects before staging.
    assert(installer::root_prepare_private() == -ENOMEM && !allocations && live.empty());
    view_error = 0;
    fixture_plan.validated = false;
    assert(installer::root_prepare_private() == -EINVAL && !allocations && live.empty());
    fixture_plan = original;
    fixture_plan.inode_count = 32769;
    allocations = 0;
    assert(installer::root_prepare_private() == -E2BIG && !allocations && live.empty());
    fixture_plan = original;
    fixture_plan.data_bytes = 256ULL << 20;
    assert(installer::root_prepare_private() == -E2BIG && !allocations && live.empty());
    fixture_plan = original;
    auto executable_record = [&]() -> xjpak2::Record *
    {
        for (auto &record : records)
            if (record.path.size == std::strlen("/apps/installer/installer.elf") &&
                !std::memcmp(record.path.data, "/apps/installer/installer.elf", record.path.size)) return &record;
        return nullptr;
    }();
    assert(executable_record);
    unsigned executable_mode = executable_record->mode;
    executable_record->mode &= ~0111U;
    assert(installer::root_prepare_private() == -EINVAL && live.empty());
    executable_record->mode = executable_mode;
    auto guide_record = [&]() -> xjpak2::Record *
    {
        for (auto &record : records)
            if (record.path.size == std::strlen("/config/README.md") &&
                !std::memcmp(record.path.data, "/config/README.md", record.path.size)) return &record;
        return nullptr;
    }();
    assert(guide_record);
    xjpak2::Span guide_path = guide_record->path;
    const uint8_t missing_guide[] = "/config/another.md";
    guide_record->path = {missing_guide, sizeof(missing_guide) - 1};
    assert(installer::root_prepare_private() == -ENOENT && live.empty());
    guide_record->path = guide_path;
    allocations = 0;
    assert(installer::root_prepare_private() == 0);
    unsigned complete_allocations = allocations;
    installer::RootStageSnapshot snapshot = {};
    assert(installer::root_stage_snapshot(&snapshot) && snapshot.state == installer::RootStageState::sealed &&
           snapshot.entries == original.inode_count && snapshot.data_bytes == original.data_bytes &&
           snapshot.epoch == fixture_epoch && !snapshot.published);
    assert(installer::root_prepare_private() == -EALREADY);
    active_task = &second_task;
    assert(installer::root_discard_private() == -EPERM);
    active_task = &first_task;
    assert(installer::root_discard_private() == 0 && live.empty());
    first_task.tid = 0; // The first BSP idle task is valid on a one-CPU boot.
    assert(installer::root_prepare_private() == 0 && installer::root_discard_private() == 0 && live.empty());
    first_task.tid = 1;
    clean_snapshot(installer::RootStageState::empty);
    for (unsigned failure = 1; failure <= complete_allocations; ++failure)
    {
        fail_at = failure;
        allocations = 0;
        assert(installer::root_prepare_private() == -ENOMEM);
        assert(live.empty());
        clean_snapshot(installer::RootStageState::empty);
    }
    fail_at = 0;
    allocations = 0;
    assert(installer::root_prepare_private() == 0 && installer::root_discard_private() == 0 && live.empty());
    std::atomic<bool> done(false);
    std::thread reader([&]
    {
        while (!done.load(std::memory_order_acquire))
        {
            installer::RootStageSnapshot current = {};
            assert(installer::root_stage_snapshot(&current) && !current.published);
            if (current.state == installer::RootStageState::sealed)
                assert(current.epoch == fixture_epoch && current.entries == original.inode_count &&
                       current.data_bytes == original.data_bytes && !current.error);
        }
    });
    for (unsigned round = 0; round < 200; ++round)
        assert(installer::root_prepare_private() == 0 && installer::root_discard_private() == 0 && live.empty());
    done.store(true, std::memory_order_release);
    reader.join();
    direct_private_cases();
    std::printf("actual private-root staging passed: %u allocation-failure prefixes; no root publication or launch\n",
                complete_allocations);
}
