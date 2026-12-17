// SPDX-License-Identifier: Apache-2.0
// Compile unchanged production policy/callback bodies with observable platform boundaries.
#include "../OpenXJ380/driver/fs/ext4/attributes.h"
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <sys/stat.h>

namespace xjext4 { using Size = size_t; }
constexpr unsigned TASK_APPLICATION_LEVEL = 2, file_symlink = 16;
constexpr int IME_FILE_WRITE = 2;
struct vfs_node { unsigned type = 0; uint32_t owner = 1000; void *handle = nullptr; bool owned = true; };
using vfs_node_t = vfs_node *;
struct task { unsigned task_level = TASK_APPLICATION_LEVEL, uid = 1000, ime_storage_depth = 0; };
using tcb_t = task *;
static task task_state;
static tcb_t active_task = &task_state;
static tcb_t get_current_task() { return active_task; }
static tcb_t task_effective_user() { return active_task; }
static uint32_t user_uid(tcb_t user) { return user ? user->uid : 0; }
static unsigned lock_depth, backend_reads, backend_writes, refreshes, access_checks;
static int last_error;
static bool deny_access;
static vfs_node_t change_owner_on_lock;
struct mutex_t {};
static mutex_t operation_lock;
static void mutex_lock(mutex_t *)
{
    assert(lock_depth == 0);
    assert(!active_task || !active_task->ime_storage_depth);
    if (change_owner_on_lock) { change_owner_on_lock->owner = 2000; change_owner_on_lock = nullptr; }
    ++lock_depth;
}
static void mutex_unlock(mutex_t *)
{
    assert(lock_depth == 1 && (!active_task || !active_task->ime_storage_depth));
    --lock_depth;
}
static void offer_read_handoff() {}
static int lock_operation(bool *recovered, bool)
{
    *recovered = false;
    mutex_lock(&operation_lock);
    return 0;
}
static tcb_t operation_owner;
static size_t operation_depth;
static bool operation_poisoned;
static bool operation_has_failed() { return operation_poisoned; }
static void poison_operations() { abort(); } // This policy test never abandons a guard.
static void checked_backend()
{
    assert(lock_depth == 1 && (!active_task || active_task->ime_storage_depth == 1));
}
static void permissions_set_file_error(int error) { last_error = error; }
static int failure(int error) { if (error < 0) permissions_set_file_error(-error); return error; }
static uint64_t realtime_ns() { return 1730000900123456789ULL; }
static uint64_t seconds_now() { return realtime_ns() / 1000000000ULL; }
static bool ext4fs_owns_node(vfs_node_t node) { return node && node->owned; }
static bool vfs_check_access(vfs_node_t, const char *, int operation)
{
    // Calling this under Guard would activate the storage privilege and bypass
    // the ordinary application's permission policy.
    assert(!lock_depth && (!active_task || !active_task->ime_storage_depth) && operation == IME_FILE_WRITE);
    ++access_checks;
    if (deny_access) { last_error = EACCES; return false; }
    return true;
}
static int vfs_last_error() { return last_error ? last_error : EIO; }

#include "ext4_guard_production.inc"

struct Volume
{
    std::map<std::string, std::string> values;
    int get_xattr(uint32_t, const char *name, void *value, size_t capacity, size_t &required) const
    {
        checked_backend();
        ++backend_reads;
        auto found = values.find(name);
        if (found == values.end()) return -ENODATA;
        required = found->second.size();
        if (capacity && capacity < required) return -ERANGE;
        if (capacity && required) memcpy(value, found->second.data(), required);
        return 0;
    }
    int list_xattr(uint32_t, char *names, size_t capacity, size_t &required) const
    {
        checked_backend();
        ++backend_reads;
        std::string output;
        for (const auto &entry : values) output += entry.first + '\0';
        required = output.size();
        if (capacity && capacity < required) return -ERANGE;
        if (capacity && required) memcpy(names, output.data(), required);
        return 0;
    }
};

struct Writer
{
    Volume *volume;
    xjext4::AttributeUpdate last_update = {};
    int set_xattr(uint32_t, const char *name, const void *value, size_t bytes, unsigned, uint64_t)
    {
        checked_backend();
        ++backend_writes;
        volume->values[name] = bytes ? std::string(static_cast<const char *>(value), bytes) : std::string();
        return 0;
    }
    int remove_xattr(uint32_t, const char *name, uint64_t)
    {
        checked_backend();
        ++backend_writes;
        return volume->values.erase(name) ? 0 : -ENODATA;
    }
    int set_attributes(uint32_t, const xjext4::AttributeUpdate &update, uint64_t)
    {
        checked_backend();
        ++backend_writes;
        last_update = update;
        return 0;
    }
};
struct Mount { Volume volume; Writer *writer; bool io_failed = false, writable = true; };
struct Node { Mount *mount; struct { uint32_t number = 12; } inode; bool deleted = false; };
static const Volume &view(Mount *mount) { return mount->volume; }
static int mutable_mount(Mount *mount)
{
    checked_backend();
    return mount->io_failed ? -EIO : mount->writable ? 0 : -EROFS;
}
static int refresh(Mount *, uint32_t = 0, uint32_t = 0, uint32_t = 0, uint32_t = 0)
{ checked_backend(); ++refreshes; return 0; }
static int mutation_result(Mount *, int error) { return failure(error); }
struct vfs_xattr_ops
{
    int (*get)(vfs_node_t, const char *, void *, size_t, size_t *);
    int (*list)(vfs_node_t, char *, size_t, size_t *);
    int (*set)(vfs_node_t, const char *, const void *, size_t, unsigned);
    int (*remove)(vfs_node_t, const char *);
};

#include "ext4_attribute_policy_production.inc"
#include "ext4_metadata_policy_production.inc"

int main()
{
    Mount mount;
    Writer writer{&mount.volume};
    mount.writer = &writer;
    Node handle = {};
    handle.mount = &mount;
    vfs_node node;
    node.handle = &handle;
    auto rejected = [&](const char *name, int error)
    {
        unsigned reads = backend_reads, writes = backend_writes, refreshed = refreshes;
        assert(attributes.set(&node, name, "x", 1, 0) == error);
        assert(attributes.remove(&node, name) == error);
        assert(backend_reads == reads && backend_writes == writes && refreshes == refreshed && !lock_depth);
    };
    rejected("system.posix_acl_access", -EOPNOTSUPP);
    rejected("system.posix_acl_default", -EOPNOTSUPP);
    rejected("system.richacl", -EOPNOTSUPP);
    rejected("system.unknown", -EOPNOTSUPP);
    rejected("unprefixed", -EOPNOTSUPP);
    rejected("unknown.attribute", -EOPNOTSUPP);
    rejected("trusted.private", -EPERM);
    rejected("security.capability", -EPERM);
    assert(attributes.set(&node, "user.binary", "b\0y", 3, 0) == 0);
    node.type = file_symlink;
    rejected("user.symlink", -EPERM);
    node.type = 0;

    // Imported protected data can be read; trusted values and names stay hidden
    // from an unprivileged caller even though other namespace reads are allowed.
    mount.volume.values["trusted.private"] = "secret";
    mount.volume.values["system.posix_acl_access"] = "imported";
    mount.volume.values["security.label"] = "label";
    size_t required = 0;
    unsigned reads = backend_reads;
    assert(attributes.get(&node, "trusted.private", nullptr, 0, &required) == -EPERM && backend_reads == reads);
    assert(attributes.get(&node, "system.posix_acl_access", nullptr, 0, &required) == 0 && required == 8);
    assert(attributes.list(&node, nullptr, 0, &required) == 0);
    std::string names(required, '\0');
    assert(attributes.list(&node, names.data(), names.size(), &required) == 0 &&
           names.find("trusted.") == std::string::npos && names.find("security.label") != std::string::npos);
    char small[2] = {'a', 'z'};
    assert(attributes.list(&node, small, 1, &required) == -ERANGE && small[1] == 'z');
    task_state.uid = 0;
    assert(attributes.get(&node, "trusted.private", nullptr, 0, &required) == 0 && required == 6);
    assert(attributes.set(&node, "trusted.native", "root", 4, 0) == 0);
    assert(attributes.set(&node, "security.native", "root", 4, 0) == 0);
    rejected("system.posix_acl_access", -EOPNOTSUPP);
    rejected("unknown.attribute", -EOPNOTSUPP);
    assert(attributes.list(&node, nullptr, 0, &required) == 0);
    names.assign(required, '\0');
    assert(attributes.list(&node, names.data(), names.size(), &required) == 0 &&
           names.find("trusted.private") != std::string::npos);

    task_state.uid = 1000;
    node.owner = 1000;
    unsigned writes = backend_writes;
    deny_access = true;
    unsigned checks = access_checks;
    assert(ext4fs_chmod(&node, 0600) == -EACCES && access_checks == checks + 1 && backend_writes == writes);
    deny_access = false;
    change_owner_on_lock = &node;
    assert(ext4fs_chmod(&node, 0600) == -EPERM && node.owner == 2000 && backend_writes == writes);
    struct timespec explicit_times[2] = {{1730000800, 123}, {1730000801, 456}};
    node.owner = 1000;
    change_owner_on_lock = &node;
    assert(ext4fs_utimens(&node, explicit_times) == -EPERM && node.owner == 2000 && backend_writes == writes);
    assert(ext4fs_chown(&node, 1000, 1000) == -EPERM && backend_writes == writes);
    node.owner = 1000;
    assert(ext4fs_chmod(&node, 0640) == 0 && writer.last_update.mode == 0640);
    assert(ext4fs_utimens(&node, explicit_times) == 0 && writer.last_update.atime_nanoseconds == 123 &&
           writer.last_update.mtime_nanoseconds == 456);
    node.owner = 2000;
    assert(ext4fs_utimens(&node, nullptr) == 0); // Ordinary write policy permits current-time updates.
    task_state.uid = 0;
    assert(ext4fs_chown(&node, 1000, 2000) == 0 && writer.last_update.uid == 1000 && writer.last_update.gid == 2000);
    assert(!lock_depth && !task_state.ime_storage_depth);
}
