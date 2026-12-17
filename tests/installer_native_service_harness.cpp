// SPDX-License-Identifier: Apache-2.0
// Actual service/jobs/registry with host user mappings and explicit external seams.
#include <mm/uaccess.h>
#define main original_job_fixture_main
#include "base_jobs.inc"
#undef main
#include <installer/service.h>
#include <rng.h>
#include <installer/native_protocol.h>
#include <cstdlib>
#include <cstdarg>
#include <vector>

static page_directory_t directory;
static device_t hardware[4];
static std::vector<void *> page_tables;
static unsigned read_copies, write_copies, entropy_calls, spawn_calls;
static unsigned fail_write_at;
static bool read_fault, entropy_missing, entropy_repeated, entropy_collapsed, defer_worker;
static bool identity_failure, identity_software_logged;
static unsigned identity_source_logs;
static int64_t spawn_result = 100;
static void *worker_argument;
static void (*worker_entry)(void *);
static xj_inst_native_submit *mutate_after_copy;

void *phys_to_virt(uint64_t value) { return reinterpret_cast<void *>(value); }
bool fault_in_user_page(page_directory_t *value, uint64_t) { assert(!host_lock_depth); return value && value->table; }
bool copy_from_user_pagedir(page_directory_t *, void *out, const void *in, size_t bytes)
{
    assert(!host_lock_depth);
    ++read_copies;
    if (read_fault) return false;
    memcpy(out, in, bytes);
    if (mutate_after_copy) { mutate_after_copy->mode = 99; mutate_after_copy = nullptr; }
    return true;
}
bool copy_to_user_pagedir(page_directory_t *, void *out, const void *in, size_t bytes)
{
    assert(!host_lock_depth);
    ++write_copies;
    if (write_copies == fail_write_at) return false;
    memcpy(out, in, bytes);
    return true;
}
uint64_t realtime_ns() { assert(!host_lock_depth); return 1793400000000000000ULL; }
bool get_hardware_random_bytes(void *out, size_t bytes)
{
    assert(!host_lock_depth && bytes == 64);
    ++entropy_calls;
    if (entropy_missing) return false;
    auto *p = static_cast<uint8_t *>(out);
    for (unsigned i = 0; i < 64; ++i) p[i] = uint8_t(entropy_repeated ? 0x22 : i + entropy_calls);
    if (entropy_collapsed)
    {
        for (unsigned group = 0; group < 4; ++group)
        {
            memset(p + 16 * group, 0x11, 16);
            p[16 * group + 7] = uint8_t(0x11 | (group << 4));
        }
    }
    return true;
}
bool get_identifier_random_bytes(void *out, size_t bytes, bool *hardware, RandomSource *source)
{
    if (hardware) *hardware = false;
    if (source) *source = RandomSource::Software;
    if (identity_failure) return false;
    if (get_hardware_random_bytes(out, bytes))
    {
        if (hardware) *hardware = true;
        if (source) *source = RandomSource::Rdseed;
        return true;
    }
    // The real software/CPUID implementation is exercised by test_rng.py.
    auto *p = static_cast<uint8_t *>(out);
    for (size_t i = 0; i < bytes; ++i) p[i] = uint8_t(i + entropy_calls + 0x50);
    return true;
}

const char *rng_source_name(RandomSource source)
{
    return source == RandomSource::Rdseed ? "rdseed" : "software";
}

int write_serial_fmt(const char *format, ...)
{
    assert(!host_lock_depth && !strcmp(format, "installer: identity random source=%s\n"));
    va_list arguments;
    va_start(arguments, format);
    const char *source = va_arg(arguments, const char *);
    identity_software_logged = !strcmp(source, "software");
    assert(identity_software_logged || !strcmp(source, "rdseed"));
    ++identity_source_logs;
    va_end(arguments);
    return 0;
}

device_t *get_device(size_t device)
{
    assert(!host_lock_depth);
    return device < 4 && hardware[device].flag ? &hardware[device] : nullptr;
}
size_t create_kernel_worker(void *entry, void *argument, const char *name)
{
    assert(!host_lock_depth && !tree_locked && !strcmp(name, "Native installer"));
    ++spawn_calls;
    if (spawn_result < 0) return size_t(spawn_result);
    worker_argument = argument;
    worker_entry = reinterpret_cast<void (*)(void *)>(entry);
    if (!defer_worker)
    {
        unsigned permissions = permission_calls;
        current = &worker;
        worker_entry(worker_argument);
        current = &user;
        assert(permission_calls == permissions);
    }
    return size_t(spawn_result);
}

static page_table_t *new_table()
{
    void *p = std::aligned_alloc(4096, 4096);
    assert(p);
    memset(p, 0, 4096);
    page_tables.push_back(p);
    return static_cast<page_table_t *>(p);
}

static uint64_t *leaf_for(void *pointer)
{
    uint64_t address = reinterpret_cast<uintptr_t>(pointer);
    page_table_t *table = directory.table;
    for (unsigned level = 4; level > 1; --level)
    {
        auto &entry = table->entries[(address >> (12 + 9 * (level - 1))) & 511].value;
        if (!entry) entry = reinterpret_cast<uintptr_t>(new_table()) | 7;
        table = reinterpret_cast<page_table_t *>(entry & PTE_ADDR_MASK);
    }
    return &table->entries[(address >> 12) & 511].value;
}

static void map_user(void *pointer, size_t bytes)
{
    uintptr_t address = reinterpret_cast<uintptr_t>(pointer) & ~4095ULL;
    uintptr_t end = (reinterpret_cast<uintptr_t>(pointer) + bytes - 1) & ~4095ULL;
    for (;; address += 4096)
    {
        *leaf_for(reinterpret_cast<void *>(address)) = address | 7;
        if (address == end) break;
    }
}

template <typename T> static T *area()
{
    static_assert(sizeof(T) <= 4096, "host region");
    void *p = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED);
    map_user(p, sizeof(T));
    auto *result = static_cast<T *>(p);
    xj_inst_native_initialize(result, sizeof(T));
    return result;
}

static int64_t call(unsigned operation, void *in, size_t in_bytes, void *out = nullptr, size_t out_bytes = 0)
{
    return int64_t(do_xapi_InstallerNative(operation, reinterpret_cast<uintptr_t>(in), in_bytes,
                                          reinterpret_cast<uintptr_t>(out), out_bytes));
}

static xj_inst_native_targets *enumerate()
{
    auto *in = area<xj_inst_native_header>();
    auto *out = area<xj_inst_native_targets>();
    assert(call(XJ_INST_NATIVE_ENUMERATE, in, sizeof(*in), out, sizeof(*out)) == 0);
    assert(out->count == 1 && out->targets[0].handle >= (1ULL << 32));
    assert(out->targets[0].bytes == nodes[1].size && out->targets[0].sector_bytes == 512);
    assert(!strcmp(out->targets[0].name, "target-one") && out->session_epoch == session.epoch);
    return out;
}

static xj_inst_native_submit *submission(uint64_t target)
{
    auto *in = area<xj_inst_native_submit>();
    in->session_epoch = session.epoch;
    in->target_handle = target;
    in->components = XJ_INST_NATIVE_COMPONENTS_FULL;
    in->filesystem = XJ_INST_NATIVE_FILESYSTEM_EXT4;
    in->mode = XJ_INST_NATIVE_MODE_FRESH;
    in->language = XJ_INST_NATIVE_LANGUAGE_PACKAGE;
    return in;
}

static void release_all(xj_inst_native_targets *targets)
{
    auto *in = area<xj_inst_native_release_targets>();
    in->count = targets->count;
    for (unsigned i = 0; i < in->count; ++i) in->handles[i] = targets->targets[i].handle;
    assert(call(XJ_INST_NATIVE_RELEASE_TARGETS, in, sizeof(*in)) == 0);
}

static xj_inst_native_handle *job_request(uint64_t handle)
{
    auto *in = area<xj_inst_native_handle>();
    in->session_epoch = session.epoch;
    in->handle = handle;
    return in;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    setup();
    directory.table = new_table();
    user_process.pagedir = &directory;
    other_process.pagedir = &directory;
    for (unsigned i = 0; i < 4; ++i)
    {
        hardware[i].flag = 1;
        hardware[i].type = DEVICE_BLOCK;
        hardware[i].size = nodes[i].size;
        hardware[i].sector_size = sectors[i];
    }
    strcpy(hardware[1].drive_name, "target-one");
    const char *name = argv[1];
    auto *header = area<xj_inst_native_header>();
    auto *info = area<xj_inst_native_info>();
    if (!strcmp(name, "unknown-op"))
        assert(call(99, nullptr, 0) == -ENOSYS && !read_copies);
    else if (!strcmp(name, "sizes"))
        assert(call(XJ_INST_NATIVE_INFO, header, sizeof(*header) - 1, info, sizeof(*info)) == -EINVAL && !read_copies);
    else if (!strcmp(name, "bad-version"))
    {
        header->version = XJ_INST_NATIVE_VERSION + 1;
        assert(call(XJ_INST_NATIVE_INFO, header, sizeof(*header), info, sizeof(*info)) == -EPROTONOSUPPORT);
    }
    else if (!strcmp(name, "reserved"))
    {
        header->reserved[1] = 1;
        assert(call(XJ_INST_NATIVE_INFO, header, sizeof(*header), info, sizeof(*info)) == -EINVAL);
    }
    else if (!strcmp(name, "read-copy-fault") || !strcmp(name, "write-copy-fault"))
    {
        read_fault = !strcmp(name, "read-copy-fault");
        if (!read_fault) fail_write_at = 1;
        assert(call(XJ_INST_NATIVE_INFO, header, sizeof(*header), info, sizeof(*info)) == -EFAULT);
    }
    else if (!strcmp(name, "kernel-pointer"))
        assert(call(XJ_INST_NATIVE_INFO, reinterpret_cast<void *>(0xffff800000100000ULL), sizeof(*header),
                    info, sizeof(*info)) == -EFAULT && !read_copies);
    else if (!strcmp(name, "upper-user") || !strcmp(name, "upper-write") || !strcmp(name, "leaf-write"))
    {
        if (!strcmp(name, "leaf-write")) *leaf_for(info) &= ~PTE_WRITEABLE;
        else directory.table->entries[(reinterpret_cast<uintptr_t>(info) >> 39) & 511].value &=
                 !strcmp(name, "upper-user") ? ~PTE_USER : ~PTE_WRITEABLE;
        assert(call(XJ_INST_NATIVE_INFO, header, sizeof(*header), info, sizeof(*info)) == -EFAULT);
    }
    else if (!strcmp(name, "not-installer"))
    {
        session = {};
        assert(call(XJ_INST_NATIVE_INFO, header, sizeof(*header), info, sizeof(*info)) == -ENODEV);
    }
    else if (!strcmp(name, "not-ready") || !strcmp(name, "fat-profile") || !strcmp(name, "no-admin"))
    {
        int expected = -EACCES;
        if (!strcmp(name, "not-ready")) { session.ready = false; expected = -ENODEV; }
        if (!strcmp(name, "fat-profile")) { session.profile = XJ_INSTALLER_PROFILE_FAT32_PAK1; expected = -EOPNOTSUPP; }
        user.admin = strcmp(name, "no-admin") != 0;
        assert(call(XJ_INST_NATIVE_INFO, header, sizeof(*header), info, sizeof(*info)) == 0);
        assert(!(info->flags & XJ_INST_NATIVE_INFO_READY) || !strcmp(name, "no-admin"));
        auto *list = area<xj_inst_native_targets>();
        assert(call(XJ_INST_NATIVE_ENUMERATE, header, sizeof(*header), list, sizeof(*list)) == expected);
        assert(!retain_calls && !entropy_calls && !spawn_calls);
    }
    else if (!strcmp(name, "enum-copy-fault") || !strcmp(name, "enum-cleanup-quarantine"))
    {
        auto *list = area<xj_inst_native_targets>();
        fail_write_at = 1;
        close_failure = !strcmp(name, "enum-cleanup-quarantine");
        assert(call(XJ_INST_NATIVE_ENUMERATE, header, sizeof(*header), list, sizeof(*list)) ==
               (close_failure ? -EIO : -EFAULT));
        assert(nodes[1].refcount == (close_failure ? 2U : 1U) && !spawn_calls);
    }
    else if (!strcmp(name, "enum-repeat"))
    {
        uint64_t last = 0;
        for (unsigned i = 0; i < 64; ++i)
        {
            auto *list = enumerate();
            assert(list->targets[0].handle > last);
            last = list->targets[0].handle;
            release_all(list);
            assert(nodes[1].refcount == 1);
        }
    }
    else if (!strcmp(name, "release-reserved") || !strcmp(name, "release-owner") ||
             !strcmp(name, "release-sibling"))
    {
        auto *list = enumerate();
        auto *in = area<xj_inst_native_release_targets>();
        in->count = 1; in->handles[0] = list->targets[0].handle;
        int expected = -EACCES;
        if (!strcmp(name, "release-reserved")) { in->handles[31] = 1; expected = -EINVAL; }
        else current = !strcmp(name, "release-sibling") ? &sibling : &other;
        assert(call(XJ_INST_NATIVE_RELEASE_TARGETS, in, sizeof(*in)) == expected && nodes[1].refcount == 2);
        current = &user; release_all(list);
    }
    else
    {
        auto *list = enumerate();
        auto *in = submission(list->targets[0].handle);
        auto *out = area<xj_inst_native_handle>();
        int expected = 0;
        if (!strcmp(name, "submit-reserved")) { in->reserved = 1; expected = -EINVAL; }
        if (!strcmp(name, "submit-options")) { in->language = 0; expected = -EOPNOTSUPP; }
        if (!strcmp(name, "submit-fat32")) { in->filesystem = XJ_INST_NATIVE_FILESYSTEM_FAT32; expected = -EOPNOTSUPP; }
        if (!strcmp(name, "submit-epoch")) { ++in->session_epoch; expected = -ESTALE; }
        if (!strcmp(name, "rng-unavailable")) entropy_missing = true;
        if (!strcmp(name, "rng-failure")) { identity_failure = true; expected = -EIO; }
        if (!strcmp(name, "rng-repeat")) { entropy_repeated = true; expected = -EIO; }
        if (!strcmp(name, "rng-collapsed")) { entropy_collapsed = true; expected = -EIO; }
        if (!strcmp(name, "submit-copy-fault")) { fail_write_at = write_copies + 1; expected = -EFAULT; }
        if (!strcmp(name, "worker-create-failure")) { spawn_result = -ENOMEM; expected = -ENOMEM; }
        if (!strcmp(name, "normal-tid-zero")) spawn_result = 0;
        if (!strcmp(name, "mutated-user-request")) mutate_after_copy = in;
        if (!strcmp(name, "factory-quarantine")) { factory_error = -EIO; factory_quarantine = true; }
        defer_worker = !strcmp(name, "deferred-worker") || !strcmp(name, "cancel-before-worker");
        assert(call(XJ_INST_NATIVE_SUBMIT, in, sizeof(*in), out, sizeof(*out)) == expected);
        if (!strcmp(name, "rng-unavailable")) assert(identity_source_logs == 1 && identity_software_logged);
        if (!strcmp(name, "rng-failure")) assert(!identity_source_logs);
        if (expected)
        {
            assert(!factory_calls);
            if (strcmp(name, "worker-create-failure")) assert(!spawn_calls);
            else assert(spawn_calls == 1 && !out->handle);
            if (!strcmp(name, "submit-copy-fault") || !strcmp(name, "worker-create-failure"))
                assert(nodes[1].refcount == 1 && nodes[0].refcount == 1);
            else release_all(list);
        }
        else
        {
            uint64_t job = out->handle;
            assert(job && spawn_calls == 1);
            auto *stored = installer::find_job(job);
            assert(stored && stored->request.factory.journal_mib == 6 && stored->request.factory.esp_bytes == 100ULL << 20);
            const auto &options = stored->request.factory;
            assert((options.identities.disk[7] & 0xf0) == 0x40 &&
                   (options.identities.root[7] & 0xf0) == 0x40 &&
                   (options.identities.esp[7] & 0xf0) == 0x40 &&
                   (options.filesystem_uuid[6] & 0xf0) == 0x40);
            assert(memcmp(options.identities.disk, options.identities.root, 16) &&
                   memcmp(options.identities.root, options.identities.esp, 16));
            auto *query_in = job_request(job);
            auto *status = area<xj_inst_native_job>();
            if (!strcmp(name, "job-owner") || !strcmp(name, "job-sibling"))
            {
                current = !strcmp(name, "job-sibling") ? &sibling : &other;
                assert(call(XJ_INST_NATIVE_QUERY, query_in, sizeof(*query_in), status, sizeof(*status)) == -EACCES);
                assert(call(XJ_INST_NATIVE_CANCEL, query_in, sizeof(*query_in)) == -EACCES);
                assert(call(XJ_INST_NATIVE_RELEASE_JOB, query_in, sizeof(*query_in)) == -EACCES);
                current = &user;
            }
            if (!strcmp(name, "cleanup-epoch"))
            {
                ++query_in->session_epoch;
                assert(call(XJ_INST_NATIVE_RELEASE_JOB, query_in, sizeof(*query_in)) == -ESTALE);
                --query_in->session_epoch;
            }
            if (!strcmp(name, "cancel-before-worker"))
                assert(call(XJ_INST_NATIVE_CANCEL, query_in, sizeof(*query_in)) == 0 && !factory_calls);
            if (defer_worker)
            {
                unsigned permissions = permission_calls;
                assert(munmap(in, 4096) == 0 && munmap(out, 4096) == 0);
                current = &worker; worker_entry(worker_argument); current = &user;
                assert(permission_calls == permissions);
            }
            if (!strcmp(name, "query-copy-fault"))
            {
                fail_write_at = write_copies + 1;
                assert(call(XJ_INST_NATIVE_QUERY, query_in, sizeof(*query_in), status, sizeof(*status)) == -EFAULT);
                fail_write_at = 0;
            }
            assert(call(XJ_INST_NATIVE_QUERY, query_in, sizeof(*query_in), status, sizeof(*status)) == 0);
            if (!strcmp(name, "factory-quarantine"))
                assert(status->state == XJ_INST_NATIVE_JOB_QUARANTINED &&
                       (status->flags & XJ_INST_NATIVE_JOB_OUTCOME_UNKNOWN));
            else
            {
                if (!strcmp(name, "cancel-before-worker")) assert(status->state == XJ_INST_NATIVE_JOB_CANCELLED);
                else assert(status->state == XJ_INST_NATIVE_JOB_SUCCEEDED &&
                            (status->flags & XJ_INST_NATIVE_JOB_ACTIVATION_DURABLE));
                if (!strcmp(name, "revoked-cleanup")) user.admin = false;
                assert(call(XJ_INST_NATIVE_RELEASE_JOB, query_in, sizeof(*query_in)) == 0);
                assert(nodes[1].refcount == 1 && nodes[0].refcount == 1);
            }
        }
    }
    // Accepted jobs reach only the explicit factory adapter; all refused
    // requests above assert that it was never called. No disk backend is linked.
    assert(!host_lock_depth && !tree_locked && backend_io == factory_calls);
    std::puts("actual native service case passed");
}
