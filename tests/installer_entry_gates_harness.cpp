// SPDX-License-Identifier: Apache-2.0
// Original test seams around the actual proprietary entry-point bodies. No
// proprietary implementation is copied into the Apache provider repository.
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <installer/session.h>
#include <installer_protocol.h>

static installer::SessionSnapshot current_session;
static unsigned snapshot_calls, device_effects, worker_effects, allocations, input_copies, output_copies;
static bool admin = true;
namespace installer
{
bool session_snapshot(SessionSnapshot *out)
{
    ++snapshot_calls;
    *out = current_session;
    return out->ready;
}
} // namespace installer

static void *test_malloc(size_t size) { ++allocations; return std::malloc(size); }
static void test_free(void *pointer) { std::free(pointer); }
static constexpr int XUT_Admin = 0, DEVICE_BLOCK = 1, XPCS_INHERIT = 0;
static constexpr uint32_t XJ380_LANGUAGE_ZH_CN = 0;
static bool permissions_have(uint64_t) { return admin; }
static uint64_t user_type_permission_mask(int) { return UINT64_MAX; }
struct page_directory_t {};
static page_directory_t directory;
static page_directory_t *xapi_current_pagedir() { return &directory; }
static bool copy_from_user_pagedir(page_directory_t *, void *to, const void *from, size_t size)
{
    ++input_copies;
    std::memcpy(to, from, size);
    return true;
}
static bool copy_to_user_pagedir(page_directory_t *, void *to, const void *from, size_t size)
{
    ++output_copies;
    std::memcpy(to, from, size);
    return true;
}
static volatile int g_installer_running;
static size_t g_installer_target_disk;
static uint32_t g_installer_mode, g_installer_language;
static uint32_t ui_language_snapshot() { return g_installer_language; }
static const char *xj380_translate(uint32_t, const char *key, const char *) { return key; }
static uint64_t g_installer_components;
static xj380_installer_log g_installer_log;
static xj380_installer_progress g_installer_progress;
struct installer_worker_args
{
    size_t disk_id;
    uint32_t mode, language;
    uint64_t components;
};
static uint64_t installer_normalize_components(uint64_t value) { return value; }
static uint32_t installer_normalize_language(uint32_t value) { return value; }
static int installer_build_precheck(size_t, uint32_t, uint64_t, uint32_t, xj380_installer_precheck *)
{
    ++device_effects;
    return -EIO;
}
static void installer_set_progress(uint32_t, uint32_t, int64_t, const char *, const char *) {}
static void installer_log_text(const char *) {}
static const char *installer_mode_name(uint32_t) { return "mode"; }
static size_t create_kernel_thread(void *, void *, char *, void *) { ++worker_effects; return 1; }
static int installer_install_to_disk(size_t, uint32_t, uint64_t, uint32_t) { ++device_effects; return -EIO; }
static int installer_fail(int result, uint32_t, const char *, const char *) { return result; }

struct device_t
{
    int type = DEVICE_BLOCK, flag = 1;
    const char *drive_name = "target";
    uint64_t size = 1ULL << 30;
    size_t sector_size = 512;
};
static device_t device;
static device_t *get_device(size_t) { ++device_effects; return &device; }
static uint64_t installer_disk_flags(device_t *) { return 0; }
static void partition_rescan_device(size_t, bool) { ++device_effects; }
static int partition_find_first_for_disk(size_t) { ++device_effects; return 1; }
static int installer_mount_first_partition(size_t, const char *, uint32_t, char *, size_t)
{
    ++device_effects;
    return 0;
}
static int installer_repair_boot_on_mounted_target(const uint8_t *, size_t) { ++device_effects; return 0; }
static int vfs_unmount(const char *) { ++device_effects; return 0; }
struct BOOT_CONFIG
{
    // Deliberately present, old-style installer intent with nonempty spans.
    uint64_t boot_flags = 1ULL << 7, installer_root_pak = 1, installer_root_pak_size = 4096;
    uint64_t system_payload_pak = 2, system_payload_pak_size = 4096;
};
static BOOT_CONFIG legacy_boot_config;
static const BOOT_CONFIG *installer_current_boot_config() { return &legacy_boot_config; }
static const uint8_t *installer_payload_virt(const BOOT_CONFIG *, size_t *) { ++device_effects; return nullptr; }
struct ProcessLaunchOptions { int credentials; };
struct Task { void *parent_group = nullptr; };
static Task task;
static Task *get_current_task() { return &task; }
static int create_user_process_with_options(char *, void *, void *, ProcessLaunchOptions)
{
    ++worker_effects;
    return 1;
}
static void switch_page_directory(page_directory_t *) {}
uint64_t do_xapi_InstallerStartEx(uint64_t, uint64_t);

#define malloc test_malloc
#define free test_free
#include "legacy_policy.inc"
#include "worker.inc"
#include "start_entries.inc"
#include "rescue_entry.inc"
#undef free
#undef malloc

static void reset_effects()
{
    snapshot_calls = device_effects = worker_effects = allocations = input_copies = output_copies = 0;
}

static void assert_no_effects(unsigned expected_input_copies = 0)
{
    assert(device_effects == 0 && worker_effects == 0 && allocations == 0);
    assert(input_copies == expected_input_copies && output_copies == 0);
}

static int64_t signed_result(uint64_t value) { return static_cast<int64_t>(value); }

int main()
{
    unsigned cases = 0;
    // A historical BOOT_FLAG_INSTALLER/config pointer cannot alter these
    // session snapshots. Ready also cannot authorize a legacy implementation.
    for (bool ready : {false, true})
    {
        current_session = {ready ? 9U : 0U, XJ380_INSTALLER_COMPONENT_DEFAULT, 2, 0, ready};
        int expected = ready ? -EOPNOTSUPP : -ENODEV;
        for (uint64_t mode : {uint64_t(XJ380_INSTALLER_MODE_FRESH), uint64_t(XJ380_INSTALLER_MODE_REPAIR_BOOT),
                              uint64_t(XJ380_INSTALLER_MODE_KEEP_USERS), uint64_t(XJ380_INSTALLER_MODE_DEVELOPER),
                              UINT64_MAX})
        {
            reset_effects();
            assert(signed_result(do_xapi_InstallerStartEx(17, mode)) == expected);
            assert(snapshot_calls == 1);
            assert_no_effects();
            ++cases;

            xj380_installer_start_options options = {};
            options.disk_id = 17;
            options.mode = static_cast<uint32_t>(mode);
            options.components = XJ380_INSTALLER_COMPONENT_DEFAULT;
            reset_effects();
            assert(signed_result(do_xapi_InstallerStartOptions(reinterpret_cast<uint64_t>(&options))) == expected);
            assert(snapshot_calls == 1);
            assert_no_effects(1);
            ++cases;
        }
        reset_effects();
        assert(signed_result(do_xapi_InstallerStart(17)) == expected);
        assert(snapshot_calls == 1);
        assert_no_effects();
        ++cases;

        xj380_installer_rescue_result rescue = {};
        reset_effects();
        assert(signed_result(do_xapi_InstallerRescue(XJ380_INSTALLER_RESCUE_REBUILD_BOOT, 17,
                                                    reinterpret_cast<uint64_t>(&rescue))) == expected);
        assert(snapshot_calls == 1);
        assert_no_effects();
        ++cases;

        // Even a stale, already published legacy worker must query the current
        // policy again before entering any installer disk implementation.
        auto *args = static_cast<installer_worker_args *>(std::malloc(sizeof(installer_worker_args)));
        *args = {17, XJ380_INSTALLER_MODE_FRESH, 0, XJ380_INSTALLER_COMPONENT_DEFAULT};
        reset_effects();
        installer_worker(args);
        assert(snapshot_calls == 1);
        assert_no_effects();
        ++cases;
    }

    admin = false;
    reset_effects();
    assert(signed_result(do_xapi_InstallerStart(17)) == -EACCES);
    assert(signed_result(do_xapi_InstallerStartEx(17, XJ380_INSTALLER_MODE_FRESH)) == -EACCES);
    xj380_installer_start_options options = {};
    assert(signed_result(do_xapi_InstallerStartOptions(reinterpret_cast<uint64_t>(&options))) == -EACCES);
    assert(signed_result(do_xapi_InstallerRescue(XJ380_INSTALLER_RESCUE_REBUILD_BOOT, 17, 1)) == -EACCES);
    assert(snapshot_calls == 0);
    assert_no_effects(1);
    cases += 4;
    std::printf("%u actual installer entry gate scenarios passed\n", cases);
}
