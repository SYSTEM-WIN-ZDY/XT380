// SPDX-License-Identifier: Apache-2.0
// Original host platform seams around actual production admission and registry.
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <sys/mman.h>
#include <unistd.h>
#include <installer/jobs.h>
#include <fs/vfs/devfs.h>
#include <task/pcb.h>
#include <user/permissions.h>

thread_local unsigned host_lock_depth;
static thread_local bool tree_locked;
static std::mutex tree_mutex;
static process_control_block user_process{17}, other_process{18}, kernel_process{0};
pcb_t kernel_group = &kernel_process;
static thread_control_block user{0, RUNNING, TASK_APPLICATION_LEVEL, &user_process, true};
static thread_control_block other{1, RUNNING, TASK_APPLICATION_LEVEL, &other_process, true};
static thread_control_block sibling{2, RUNNING, TASK_APPLICATION_LEVEL, &user_process, true};
static thread_control_block worker{3, RUNNING, TASK_KERNEL_LEVEL, &kernel_process, true};
static tcb_t worker_instance = &worker;
static thread_control_block boot{0, RUNNING, TASK_IDLE_LEVEL, &kernel_process, true};
static thread_local tcb_t current = &user;
tcb_t get_current_task() { return current; }
static std::atomic<unsigned> worker_references;
bool scheduler_task_referenced(tcb_t task)
{
    return task == worker_instance && worker_references.load() != 0;
}
#include "block_access_host.inc"

static vfs_node nodes[4];
static uint32_t sectors[4] = {2048, 512, 512, 2048};
static bool writable[4] = {false, true, true, false};
static installer::JobSessionView session;
static int session_error;
static unsigned retain_calls, close_calls, permission_calls, factory_calls, backend_io;
static bool retain_quarantine, close_failure, flip_epoch, block_factory, incomplete_factory;
static int factory_error;
static bool factory_quarantine, abandon_factory;
static bool ambiguous_activation, unflagged_io_error, probe_failure;
static bool revoke_during_retain;
static bool end_after_factory_pause;
static unsigned probe_releases;
static std::atomic<bool> factory_entered, factory_continue;

void vfs_child_lock()
{
    assert(!host_lock_depth && !tree_locked);
    tree_mutex.lock();
    tree_locked = true;
}

void vfs_child_unlock()
{
    assert(tree_locked);
    tree_locked = false;
    tree_mutex.unlock();
}

bool vfs_node_retiring_locked(vfs_node_t node)
{
    assert(tree_locked);
    return node->retiring;
}

int vfs_close(vfs_node_t node)
{
    assert(!host_lock_depth && !tree_locked && node && node->refcount > 1);
    ++close_calls;
    if (close_failure) return -EIO;
    std::lock_guard<std::mutex> lock(tree_mutex);
    --node->refcount;
    return 0;
}

bool permissions_have(uint8_t required)
{
    assert(!host_lock_depth && required == user_type_permission_mask(XUT_Admin));
    ++permission_calls;
    return current && current->admin;
}

int block_access_resolve_node(vfs_node_t node, BlockExtent *output)
{
    assert(!host_lock_depth && node);
    return block_access_resolve(node->device, node->generation, output);
}

int devfs_retain_block(uint32_t device, uint64_t generation, DevfsBlockReference *output)
{
    assert(!host_lock_depth);
    ++retain_calls;
    *output = {};
    BlockExtent extent = {};
    int error = block_access_resolve(device, generation, &extent);
    if (error) return error;
    assert(device < 4);
    ++nodes[device].refcount;
    *output = {&nodes[device], extent, extent.bytes, sectors[device], writable[device], retain_quarantine};
    if (flip_epoch) ++session.epoch;
    if (revoke_during_retain) current->admin = false;
    return retain_quarantine ? -EIO : 0;
}

namespace installer
{
bool session_job_view(JobSessionView *output)
{
    assert(!host_lock_depth);
    *output = session;
    return true;
}

int session_validate_job_view(const JobSessionView &view)
{
    assert(!host_lock_depth);
    if (session_error) return session_error;
    if (!view.ready || view.epoch != session.epoch || view.source != session.source) return -ESTALE;
    BlockExtent current_extent;
    int error = block_access_resolve_node(view.source, &current_extent);
    if (error) return error;
    return current_extent.generation == view.source_extent.generation ? 0 : -ESTALE;
}
} // namespace installer

int installer_build_ext4_disk(vfs_node_t target, vfs_node_t source, const xjinstaller::FactoryOptions *,
                              const void *, size_t, xjinstaller::FactoryStatus *status)
{
    assert(!host_lock_depth && !tree_locked && current == worker_instance && source == &nodes[0]);
    ++factory_calls;
    BlockExtent extent;
    assert(block_access_resolve_node(target, &extent) == 0);
    BlockAccessToken lease;
    assert(block_access_claim(extent, true, &lease) == 0);
    assert(block_access_validate_owned_exclusive(lease, extent, 0, extent.bytes) == 0);
    if (block_factory)
    {
        factory_entered = true;
        while (!factory_continue.load()) std::this_thread::yield();
        if (end_after_factory_pause) return -EINTR;
    }
    if (abandon_factory)
    {
        installer::jobs_abandon_worker(current, current->tid + 1);
        installer::jobs_abandon_worker(current, current->tid);
        block_access_poison(lease);
        return -EINTR;
    }
    if (factory_error && !factory_quarantine)
    {
        assert(block_access_release(lease) == 0);
        status->error = factory_error;
        return factory_error;
    }
    ++backend_io;
    status->io_started = true;
    if (ambiguous_activation || unflagged_io_error)
    {
        status->activation_attempted = ambiguous_activation;
        status->quarantined = ambiguous_activation;
        status->error = -EIO;
        block_access_poison(lease);
        return -EIO;
    }
    if (factory_quarantine)
    {
        status->io_failed = status->quarantined = true;
        status->error = -EIO;
        block_access_poison(lease);
        return -EIO;
    }
    status->phase = xjinstaller::FactoryPhase::Complete;
    status->complete = status->activation_durable = !incomplete_factory;
    assert(block_access_release(lease) == 0);
    return 0;
}

static int observed_probe_release(BlockAccessToken token)
{
    ++probe_releases;
    if (probe_failure) block_access_poison(token);
    return block_access_release(token);
}

#define block_access_release observed_probe_release
#include "jobs_production.inc"
#undef block_access_release

static BlockExtent resolve(unsigned device)
{
    BlockExtent result;
    assert(block_access_resolve(device, 0, &result) == 0);
    return result;
}

static void setup()
{
    assert(block_access_register_whole(0, 512ULL << 20, false) == 0);
    assert(block_access_publish_device(0, block_access_generation(0)) == 0);
    assert(block_access_register_whole(1, 256ULL << 20, true) == 0);
    assert(block_access_publish_device(1, block_access_generation(1)) == 0);
    assert(block_access_register_slice(2, 1, 4096, 1ULL << 20) == 0);
    assert(block_access_publish_device(2, block_access_generation(2)) == 0);
    assert(block_access_register_slice(3, 0, 4096, 1ULL << 20) == 0);
    assert(block_access_publish_device(3, block_access_generation(3)) == 0);
    for (unsigned i = 0; i < 4; ++i) nodes[i] = {1, i, block_access_generation(i), resolve(i).bytes, false};
    static const uint8_t package[] = {1, 2, 3, 4};
    session = {5, XJ380_INSTALLER_COMPONENT_ALL, XJ_INSTALLER_PROFILE_EXT4_PAK2, __UINT32_MAX__,
               &nodes[0], resolve(0), package, sizeof(package), true};
    current = &boot;
    BlockAccessToken source_lease;
    assert(block_access_claim(resolve(0), true, &source_lease) == 0);
    current = &user;
}

static installer::JobHandle select(unsigned device = 1)
{
    installer::JobHandle handle = 0;
    assert(installer::jobs_select_target(device, block_access_generation(device), &handle) == 0 && handle);
    return handle;
}

static installer::JobRequest request()
{
    installer::JobRequest value = {};
    value.mode = XJ380_INSTALLER_MODE_FRESH;
    value.language = session.language;
    value.components = session.components;
    return value;
}

static installer::JobHandle queue(installer::JobHandle target)
{
    auto value = request();
    installer::JobHandle handle = 0;
    assert(installer::jobs_queue(target, &value, &handle) == 0 && handle);
    return handle;
}

static installer::JobSnapshot query(installer::JobHandle job)
{
    installer::JobSnapshot value;
    assert(installer::jobs_query(job, &value) == 0 && value.handle == job);
    return value;
}

static void run_job(installer::JobHandle job, int expected = 0)
{
    unsigned before_permissions = permission_calls;
    current = worker_instance;
    assert(installer::jobs_run(job) == expected);
    assert(permission_calls == before_permissions); // Worker Root never repairs admission.
    current = &user;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    setup();
    const char *name = argv[1];
    using namespace installer;
    if (!strcmp(name, "normal"))
    {
        auto target = select(), job = queue(target);
        assert(nodes[0].refcount == 2 && nodes[1].refcount == 2);
        assert(query(job).state == JobState::Queued);
        assert(jobs_release_target(target) == -ENOENT);
        run_job(job);
        auto final = query(job);
        assert(final.state == JobState::Succeeded && final.factory.complete && final.factory.activation_durable);
        assert(jobs_release(job) == 0 && nodes[0].refcount == 1 && nodes[1].refcount == 1);
        assert(jobs_query(job, &final) == -ENOENT);
    }
    else if (!strcmp(name, "no-admin") || !strcmp(name, "not-ready") || !strcmp(name, "fat-profile"))
    {
        int expected = -EACCES;
        if (!strcmp(name, "no-admin")) user.admin = false;
        if (!strcmp(name, "not-ready")) { session.ready = false; expected = -ENODEV; }
        if (!strcmp(name, "fat-profile")) { session.profile = XJ_INSTALLER_PROFILE_FAT32_PAK1; expected = -EOPNOTSUPP; }
        JobHandle handle = 99;
        assert(jobs_select_target(1, nodes[1].generation, &handle) == expected && !handle);
        assert(!retain_calls && !factory_calls && !backend_io);
    }
    else if (!strcmp(name, "source-target") || !strcmp(name, "slice-target") ||
             !strcmp(name, "readonly-target") || !strcmp(name, "sector-target") ||
             !strcmp(name, "no-flush") || !strcmp(name, "mounted-target") || !strcmp(name, "stale-select"))
    {
        unsigned device = 1;
        int expected = -EOPNOTSUPP;
        if (!strcmp(name, "source-target")) { device = 0; writable[0] = true; sectors[0] = 512; expected = -EBUSY; }
        if (!strcmp(name, "slice-target")) device = 2;
        if (!strcmp(name, "readonly-target")) writable[1] = false;
        if (!strcmp(name, "sector-target")) sectors[1] = 2048;
        if (!strcmp(name, "no-flush")) devices[1].flush_supported = false;
        if (!strcmp(name, "mounted-target"))
        {
            BlockAccessToken mounted;
            assert(block_access_claim(resolve(2), false, &mounted) == 0);
            expected = -EBUSY;
        }
        JobHandle handle = 99;
        uint64_t generation = nodes[device].generation;
        if (!strcmp(name, "stale-select")) { ++generation; expected = -ENODEV; }
        assert(jobs_select_target(device, generation, &handle) == expected && !handle);
        assert(nodes[device].refcount == 1 && !factory_calls && !backend_io);
    }
    else if (!strcmp(name, "owner") || !strcmp(name, "owner-reuse"))
    {
        auto target = select();
        if (!strcmp(name, "owner")) current = &sibling;
        else ++user.tid;
        JobHandle job = 0;
        auto value = request();
        assert(jobs_queue(target, &value, &job) == -EACCES && !job);
        assert(jobs_release_target(target) == -EACCES);
    }
    else if (!strcmp(name, "epoch") || !strcmp(name, "options"))
    {
        auto target = select();
        auto value = request();
        JobHandle job = 0;
        if (!strcmp(name, "epoch")) { ++session.epoch; assert(jobs_queue(target, &value, &job) == -ESTALE); }
        else
        {
            for (unsigned mode = 1; mode < 5; ++mode)
            { value.mode = mode; assert(jobs_queue(target, &value, &job) == -EOPNOTSUPP); }
            value = request(); value.language = 0; assert(jobs_queue(target, &value, &job) == -EOPNOTSUPP);
            value = request(); value.components = 0; assert(jobs_queue(target, &value, &job) == -EOPNOTSUPP);
            value = request(); value.filesystem = 1; assert(jobs_queue(target, &value, &job) == -EOPNOTSUPP);
            assert(!job && !backend_io);
        }
        user.admin = false;
        assert(jobs_release_target(target) == 0); // Cleanup does not need restored privilege.
        assert(nodes[1].refcount == 1 && !factory_calls);
    }
    else if (!strcmp(name, "cancel"))
    {
        auto job = queue(select());
        assert(jobs_cancel_queued(job) == 0 && query(job).state == JobState::Cancelled);
        run_job(job, -EBUSY);
        assert(nodes[0].refcount == 1 && nodes[1].refcount == 1 && !factory_calls);
        assert(jobs_release(job) == 0);
    }
    else if (!strcmp(name, "duplicate"))
    {
        auto target = select(), another = select(), job = queue(target);
        auto value = request(); JobHandle duplicate = 0;
        assert(jobs_queue(another, &value, &duplicate) == -EBUSY && !duplicate);
        run_job(job);
        run_job(job, -EBUSY);
        assert(factory_calls == 1);
        assert(jobs_release(job) == 0 && jobs_release_target(another) == 0);
    }
    else if (!strcmp(name, "worker"))
    {
        auto job = queue(select());
        assert(jobs_run(job) == -EPERM && !factory_calls);
        current = &other; JobSnapshot snapshot;
        assert(jobs_query(job, &snapshot) == -EACCES);
        current = &user; user.admin = false;
        assert(jobs_query(job, &snapshot) == -EACCES);
        user.admin = true; run_job(job); assert(factory_calls == 1);
    }
    else if (!strcmp(name, "stale-worker") || !strcmp(name, "source-worker"))
    {
        auto job = queue(select());
        int expected = -ENODEV;
        if (!strcmp(name, "stale-worker")) assert(block_access_unregister(1) == 0);
        else { session_error = -ESTALE; expected = -ESTALE; }
        run_job(job, expected);
        assert(query(job).state == JobState::Failed && !factory_calls && !backend_io);
        assert(jobs_release(job) == 0);
    }
    else if (!strcmp(name, "factory-error") || !strcmp(name, "factory-quarantine") ||
             !strcmp(name, "incomplete-factory") || !strcmp(name, "abandon") ||
             !strcmp(name, "ambiguous-activation") || !strcmp(name, "unflagged-io-error"))
    {
        auto job = queue(select());
        int expected = -EIO;
        if (!strcmp(name, "factory-error")) { factory_error = -EINVAL; expected = -EINVAL; }
        if (!strcmp(name, "factory-quarantine")) factory_quarantine = true;
        if (!strcmp(name, "incomplete-factory")) incomplete_factory = true;
        if (!strcmp(name, "abandon")) abandon_factory = true;
        if (!strcmp(name, "ambiguous-activation")) ambiguous_activation = true;
        if (!strcmp(name, "unflagged-io-error")) unflagged_io_error = true;
        run_job(job, expected);
        auto result = query(job);
        if (factory_error)
        { assert(result.state == JobState::Failed); assert(jobs_release(job) == 0); }
        else
        {
            assert(result.state == JobState::Quarantined && jobs_release(job) == -EIO);
            assert(nodes[0].refcount == 2 && nodes[1].refcount == 2);
            assert(result.outcome_unknown);
            if (ambiguous_activation)
                assert(result.factory.activation_attempted && !result.factory.activation_durable);
            JobHandle target; assert(jobs_select_target(1, nodes[1].generation, &target) == -EIO);
        }
    }
    else if (!strcmp(name, "snapshot-race"))
    {
        auto job = queue(select());
        block_factory = true;
        std::thread execution([&] { current = &worker; assert(jobs_run(job) == 0); });
        while (!factory_entered.load()) std::this_thread::yield();
        for (unsigned i = 0; i < 1000; ++i)
        {
            auto snapshot = query(job);
            assert(snapshot.state == JobState::Running && !snapshot.factory.complete && !snapshot.factory.io_started);
        }
        factory_continue = true;
        execution.join();
        assert(query(job).state == JobState::Succeeded && query(job).factory.complete);
        assert(jobs_release(job) == 0);
    }
    else if (!strcmp(name, "pin-overflow") || !strcmp(name, "queue-failure"))
    {
        auto target = select();
        if (!strcmp(name, "pin-overflow")) nodes[0].refcount = __UINT32_MAX__;
        else nodes[0].retiring = true;
        auto value = request(); JobHandle job;
        assert(jobs_queue(target, &value, &job) == (!strcmp(name, "pin-overflow") ? -EOVERFLOW : -EBUSY));
        assert(!job && jobs_release_target(target) == 0 && !factory_calls);
    }
    else if (!strcmp(name, "retain-quarantine") || !strcmp(name, "close-quarantine"))
    {
        if (!strcmp(name, "retain-quarantine"))
        {
            retain_quarantine = true; JobHandle target;
            assert(jobs_select_target(1, nodes[1].generation, &target) == -EIO && !target);
            assert(nodes[1].refcount == 2 && !close_calls);
        }
        else
        {
            auto job = queue(select()); close_failure = true;
            assert(jobs_cancel_queued(job) == -EIO && query(job).state == JobState::Quarantined);
            assert(nodes[0].refcount == 2 && nodes[1].refcount == 2);
        }
    }
    else if (!strcmp(name, "capacity"))
    {
        JobHandle handles[target_capacity];
        for (auto &handle : handles) handle = select();
        JobHandle handle = 0; assert(jobs_select_target(1, nodes[1].generation, &handle) == -ENOSPC && !handle);
        uint64_t last = handles[target_capacity - 1];
        for (auto old : handles) assert(jobs_release_target(old) == 0);
        auto newer = select(); assert(newer > last && jobs_release_target(handles[0]) == -ENOENT);
        assert(jobs_release_target(newer) == 0);
    }
    else if (!strcmp(name, "counter"))
    {
        installer::next_handle = __UINT64_MAX__;
        JobHandle handle; assert(jobs_select_target(1, nodes[1].generation, &handle) == -EOVERFLOW && !handle);
        assert(!retain_calls);
    }
    else if (!strcmp(name, "probe-quarantine"))
    {
        probe_failure = true;
        JobHandle target;
        assert(jobs_select_target(1, nodes[1].generation, &target) == -EIO && !target);
        assert(probe_releases == 1 && nodes[1].refcount == 2 && !close_calls);
        assert(!factory_calls && !backend_io);
    }
    else if (!strcmp(name, "job-capacity"))
    {
        JobHandle handles[job_capacity];
        for (auto &handle : handles) { handle = queue(select()); run_job(handle); }
        auto target = select();
        JobHandle job; auto value = request();
        assert(jobs_queue(target, &value, &job) == -ENOSPC && !job);
        assert(jobs_release_target(target) == 0);
        for (auto handle : handles) assert(jobs_release(handle) == 0);
        assert(nodes[0].refcount == 1 && nodes[1].refcount == 1);
    }
    else if (!strcmp(name, "raw-slot"))
    {
        auto target = select();
        assert(target > __UINT32_MAX__);
        JobHandle job; auto value = request();
        assert(jobs_queue(1, &value, &job) == -ENOENT && !job);
        assert(jobs_release_target(target) == 0 && !factory_calls && !backend_io);
    }
    else if (!strcmp(name, "revoked-admission"))
    {
        auto target = select();
        user.admin = false;
        JobHandle job; auto value = request();
        assert(jobs_queue(target, &value, &job) == -EACCES && !job);
        assert(nodes[0].refcount == 1 && nodes[1].refcount == 2);
        assert(jobs_release_target(target) == 0 && !factory_calls && !backend_io);
    }
    else if (!strcmp(name, "revoked-during-select"))
    {
        revoke_during_retain = true;
        JobHandle target;
        assert(jobs_select_target(1, nodes[1].generation, &target) == -EACCES && !target);
        assert(nodes[1].refcount == 1 && !factory_calls && !backend_io);
    }
    else if (!strcmp(name, "null-arguments"))
    {
        JobHandle handle = 99;
        assert(jobs_queue(1, nullptr, &handle) == -EINVAL && !handle);
        assert(jobs_select_target(1, 0, &handle) == -EINVAL && !handle);
        assert(jobs_queue(1, nullptr, nullptr) == -EINVAL);
        assert(jobs_select_target(1, nodes[1].generation, nullptr) == -EINVAL);
        assert(jobs_query(1, nullptr) == -EINVAL);
        assert(!retain_calls && !factory_calls && !backend_io);
    }
    else if (!strcmp(name, "live-worker-reap") || !strcmp(name, "worker-cookie-reuse") ||
             !strcmp(name, "worker-tid-mismatch"))
    {
        void *worker_page = nullptr;
        size_t page_bytes = size_t(sysconf(_SC_PAGESIZE));
        if (!strcmp(name, "worker-cookie-reuse"))
        {
            worker_page = mmap(nullptr, page_bytes, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
            assert(worker_page != MAP_FAILED);
            worker_instance = static_cast<tcb_t>(worker_page);
            *worker_instance = worker;
        }
        else if (!strcmp(name, "live-worker-reap")) worker_instance->tid = 0;
        uint64_t captured_tid = worker_instance->tid;
        auto job = queue(select());
        block_factory = end_after_factory_pause = true;
        std::thread execution([&] { current = worker_instance; assert(jobs_run(job) == -EIO); });
        while (!factory_entered.load()) std::this_thread::yield();
        assert(query(job).state == JobState::Running);
        if (!strcmp(name, "worker-cookie-reuse"))
        {
            __atomic_store_n(&worker_instance->status, DEATH, __ATOMIC_RELEASE);
            block_access_abandon_owner(worker_instance, captured_tid);
            jobs_abandon_worker(worker_instance, captured_tid);
            assert(mprotect(worker_page, page_bytes, PROT_NONE) == 0);
            jobs_reap_abandoned();
            jobs_abandon_worker(worker_instance, captured_tid);
            block_access_reap_abandoned();
        }
        else if (!strcmp(name, "worker-tid-mismatch"))
        {
            __atomic_store_n(&worker_instance->tid, captured_tid + 1, __ATOMIC_RELEASE);
            worker_references = 1;
            jobs_reap_abandoned();
            block_access_abandon_owner(worker_instance, captured_tid);
        }
        else
        {
            __atomic_store_n(&worker_instance->status, DEATH, __ATOMIC_RELEASE);
            const unsigned retained_references[] = {1U, 2U, 4U};
            for (unsigned selected : retained_references)
            {
                worker_references = selected;
                jobs_reap_abandoned();
                assert(query(job).state == JobState::Running);
            }
            worker_references = 0;
            block_access_reap_abandoned();
            jobs_reap_abandoned();
        }
        auto final = query(job);
        assert(final.state == JobState::Quarantined && final.outcome_unknown && final.error == -EINTR);
        assert(nodes[0].refcount == 2 && nodes[1].refcount == 2);
        assert(jobs_release(job) == -EIO);
        factory_continue = true;
        execution.join();
        jobs_reap_abandoned();
        assert(!backend_io);
        if (worker_page)
        {
            assert(munmap(worker_page, page_bytes) == 0);
            jobs_reap_abandoned();
            block_access_reap_abandoned();
        }
    }
    else assert(false);
    assert(!host_lock_depth && !tree_locked);
    std::puts("actual installer job scenario passed");
}
