// SPDX-License-Identifier: Apache-2.0
#pragma once

// Private to render_device.cpp. Original implementation of the Linux sync-file
// ABI; no Linux implementation is linked. Every fence exported here describes
// work that the existing synchronous renderer has ALREADY completed. This must
// be replaced with a pending/error state machine before submission becomes async.
struct CompletedSync
{
    uint64_t timestamp_ns;
    char     name[32];
};

struct SyncMerge
{
    char     name[32];
    int32_t  second_fd, fence_fd;
    uint32_t flags, padding;
};

struct SyncPointInfo
{
    char     object_name[32], driver_name[32];
    int32_t  status;
    uint32_t flags;
    uint64_t timestamp_ns;
};

struct SyncFileInfo
{
    char     name[32];
    int32_t  status;
    uint32_t flags, count, padding;
    uint64_t points;
};

struct SyncDeadline
{
    uint64_t time_ns, padding;
};

static_assert(sizeof(SyncMerge) == 48 && sizeof(SyncPointInfo) == 80 && sizeof(SyncFileInfo) == 56 &&
                  sizeof(SyncDeadline) == 16,
              "Linux x86-64 sync-file ABI");

int sync_fsid;
vfs_callback sync_callbacks;

bool is_sync_file(vfs_node_t node)
{
    int id = __atomic_load_n(&sync_fsid, __ATOMIC_ACQUIRE);
    return id && node && node->fsid == id;
}

void close_sync_file(void *opaque)
{
    free(opaque);
}

errno_t poll_sync_file(void *, size_t events)
{
    // A completed sync-file is readable indefinitely, never writable. Errors
    // are returned by submission before any success fence can be published.
    return events & 1U;
}

int register_sync_files()
{
    if (sync_fsid) return 0; // Caller owns registration_lock.
    sync_callbacks       = callbacks;
    sync_callbacks.close = close_sync_file;
    sync_callbacks.poll  = poll_sync_file;
    sync_callbacks.map   = map_prime;
    sync_callbacks.stat  = stat_prime;
    int id               = 0;
    int result = vfs_regist_checked("syncfile", &sync_callbacks, -1, 0x01021994, &id);
    if (!result) __atomic_store_n(&sync_fsid, id, __ATOMIC_RELEASE);
    return result;
}

int publish_completed_sync(const CompletedSync &value, FdOperation &publisher)
{
    auto *state      = static_cast<CompletedSync *>(calloc(1, sizeof(CompletedSync)));
    auto *descriptor = static_cast<fd_file_handle *>(calloc(1, sizeof(fd_file_handle)));
    vfs_node_t node  = vfs_node_alloc(NULL, "anon_inode:sync_file");
    if (!state || !descriptor || !node)
    {
        free(state);
        free(descriptor);
        if (node)
        {
            free(node->name);
            free(node);
        }
        return -ENOMEM;
    }
    *state           = value;
    state->name[31]   = 0;
    node->type       = file_stream | file_delete;
    node->mode       = 0400;
    node->owner      = user_uid(task_effective_user());
    node->group      = user_gid(task_effective_user());
    node->fsid       = __atomic_load_n(&sync_fsid, __ATOMIC_ACQUIRE);
    node->handle     = state;
    node->flags = descriptor->flags = O_RDONLY | O_CLOEXEC;
    descriptor->node = node;
    int result = publisher.install(get_current_task()->parent_group, descriptor, 0, false);
    if (result < 0) fd_retire_handle(descriptor);
    return result;
}

void withdraw_sync_file(int fd, FdOperation &publisher)
{
    // A concurrent close/dup2 can reuse the number during user-copy failure.
    // The publisher pins the original description; never close its replacement.
    auto *removed = fd_detach_descriptor_if(get_current_task()->parent_group, fd, publisher.get());
    if (removed) fd_retire_handle(removed);
}

int pin_completed_sync(int fd, FdOperation &pin)
{
    int result = pin.acquire(fd);
    if (result) return result;
    auto *file = pin.get();
    return file && is_sync_file(file->node) ? 0 : -EINVAL;
}

int sync_file_ioctl(vfs_node_t node, uint32_t request, uint64_t user)
{
    auto *state = static_cast<const CompletedSync *>(node->handle);
    if (request == 0xc0303e03U) // SYNC_IOC_MERGE
    {
        SyncMerge args{};
        if (!copy_in(&args, user, sizeof(args))) return -EFAULT;
        if (args.flags || args.padding) return -EINVAL;
        FdOperation second, publisher;
        int result = pin_completed_sync(args.second_fd, second);
        if (result) return result;
        auto *other = static_cast<const CompletedSync *>(second.get()->node->handle);
        CompletedSync merged{};
        merged.timestamp_ns = state->timestamp_ns > other->timestamp_ns ? state->timestamp_ns : other->timestamp_ns;
        memcpy(merged.name, args.name, sizeof(merged.name));
        result = publish_completed_sync(merged, publisher);
        if (result < 0) return result;
        args.fence_fd = result;
        if (!copy_out(user, &args, sizeof(args)))
        {
            withdraw_sync_file(result, publisher);
            return -EFAULT;
        }
        return 0;
    }
    if (request == 0xc0383e04U) // SYNC_IOC_FILE_INFO
    {
        SyncFileInfo args{};
        if (!copy_in(&args, user, sizeof(args))) return -EFAULT;
        if (args.flags || args.padding) return -EINVAL;
        if (args.count)
        {
            SyncPointInfo point{};
            memcpy(point.object_name, state->name, sizeof(point.object_name));
            const char driver[] = "xj380-virtio";
            memcpy(point.driver_name, driver, sizeof(driver));
            point.status       = 1;
            point.timestamp_ns = state->timestamp_ns;
            if (!copy_out(args.points, &point, sizeof(point))) return -EFAULT;
        }
        memcpy(args.name, state->name, sizeof(args.name));
        args.status = 1;
        args.count  = 1;
        return copy_out(user, &args, sizeof(args)) ? 0 : -EFAULT;
    }
    if (request == 0x40103e05U) // SYNC_IOC_SET_DEADLINE (hint for already completed work)
    {
        SyncDeadline args{};
        if (!copy_in(&args, user, sizeof(args))) return -EFAULT;
        return args.padding ? -EINVAL : 0;
    }
    return -ENOTTY;
}
