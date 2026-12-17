/* Product XAPI file implementation must stay outside provider CLEAR_RUN. */
#include "../OpenXJ380/kernel/syscall/xapi/xfile.cpp"

#include <fs/ext4/ext4.h>
#include <fs/iso9660/iso9660.h>
#include <xmount.h>

static int xfile_snapshot_mount_points(XMountPoint *points, unsigned capacity)
{
    struct Frame
    {
        list_t next;
        vfs_node_t parent;
        size_t length;
    };
    Frame stack[128];
    unsigned depth = 0, visited = 0;
    char path[XMOUNT_PATH_MAX] = "/";
    size_t length = 1;
    int count = 0, error = 0;

    // Every mount's ancestors already exist in the VFS cache. Snapshot those
    // paths without scanning disks or invoking backend callbacks under the
    // child lock. Bound both traversal work and stack use; no vnode escapes.
    vfs_child_lock();
    vfs_node_t parent = rootdir;
    list_t next = parent ? parent->child : NULL;
    if (parent && parent->is_mount && (parent->type & file_dir)) strcpy(points[count++].path, "/");
    while (next || depth)
    {
        if (!next)
        {
            Frame frame = stack[--depth];
            next = frame.next;
            parent = frame.parent;
            length = frame.length;
            path[length] = '\0';
            continue;
        }
        if (++visited > 65536) { error = -E2BIG; break; }
        vfs_node_t node = (vfs_node_t)next->data;
        next = next->next;
        if (!node || node->parent != parent || !(node->type & file_dir) ||
            (node->type & (file_delete | file_unlinked | file_symlink)) || !node->name || !node->name[0]) continue;
        size_t name_length = xapi_strnlen(node->name, sizeof(path));
        size_t previous_length = length;
        size_t separator = length > 1 ? 1 : 0;
        if (name_length >= sizeof(path) - length - separator) { error = -ENAMETOOLONG; break; }
        if (separator) path[length++] = '/';
        memcpy(path + length, node->name, name_length + 1);
        length += name_length;
        if (node->is_mount)
        {
            if ((unsigned)count == capacity) { error = -ENOSPC; break; }
            memcpy(points[count++].path, path, length + 1);
        }
        if (node->child)
        {
            if (depth == sizeof(stack) / sizeof(stack[0])) { error = -ELOOP; break; }
            stack[depth++] = {next, parent, previous_length};
            parent = node;
            next = node->child;
        }
        else
        {
            length = previous_length;
            path[length] = '\0';
        }
    }
    vfs_child_unlock();
    return error ? error : count;
}

uint64_t do_xapi_EnumMountPoints(uint64_t user_points, uint64_t capacity)
{
    page_directory_t *pagedir = xapi_current_pagedir();
    if (!pagedir || !user_points) return (uint64_t)-EFAULT;
    if (!capacity || capacity > XMOUNT_MAX_POINTS) return (uint64_t)-EINVAL;
    XMountPoint *points = (XMountPoint *)calloc((size_t)capacity, sizeof(XMountPoint));
    if (!points) return (uint64_t)-ENOMEM;
    int count = xfile_snapshot_mount_points(points, (unsigned)capacity);
    int visible = 0;
    for (int i = 0; i < count; ++i)
    {
        // Resolve and authorize outside the spin lock. A point may disappear
        // after the snapshot; normal VFS lookup/reference rules handle that.
        vfs_node_t node = vfs_open(points[i].path);
        if (!node) continue;
        if (node->is_mount && (node->type & file_dir) && vfs_check_access(node, NULL, IME_FILE_STAT))
            points[visible++] = points[i];
        vfs_close(node);
    }
    if (count >= 0 && visible &&
        !copy_to_user_pagedir(pagedir, (void *)user_points, points, (size_t)visible * sizeof(XMountPoint)))
        count = -EFAULT;
    free(points);
    return count < 0 ? (uint64_t)(int64_t)count : (uint64_t)visible;
}

uint64_t do_xapi_QueryMountInfo(uint64_t user_path, uint64_t user_info)
{
    page_directory_t *pagedir = xapi_current_pagedir();
    if (!pagedir || !user_info) return (uint64_t)-EFAULT;

    char *path = NULL;
    int error = xapi_copy_string_from_user(&path, (const char *)user_path, XAPI_USER_PATH_MAX);
    if (error < 0) return (uint64_t)error;
    vfs_node_t node = vfs_open(path);
    free(path);
    if (!node) return (uint64_t)-vfs_last_error();
    if (!vfs_check_access(node, NULL, IME_FILE_STAT))
    {
        error = -vfs_last_error();
        vfs_close(node);
        return (uint64_t)error;
    }
    if (!node->is_mount || !(node->type & file_dir))
    {
        vfs_close(node);
        return (uint64_t)-ENODEV;
    }

    XMountInfo info = {};
    const char *name = node->name && node->name[0] ? node->name : "/";
    strncpy(info.name, name, sizeof(info.name) - 1);
    vfs_filesystem_t filesystem = get_filesystem_node(node);
    if (filesystem) strncpy(info.filesystem, filesystem->name, sizeof(info.filesystem) - 1);

    // Holding the open mount vnode prevents unmount while its backend reports
    // usage. Do not use statfs's compatibility defaults for other filesystems.
    struct statfs usage = {};
    error = -EOPNOTSUPP;
    if (ext4fs_owns_node(node)) error = ext4fs_statfs(node, &usage);
    else if (iso9660fs_owns_node(node)) error = iso9660fs_statfs(node, &usage);
    else if (filesystem && !strcmp(filesystem->name, "fatfs")) error = fatfs_statfs(node, &usage);
    if (error == 0)
    {
        uint64_t block_size = usage.f_frsize ? usage.f_frsize : usage.f_bsize;
        if (block_size && usage.f_blocks <= (uint64_t)-1 / block_size)
        {
            uint64_t free_blocks = MIN(usage.f_bfree, usage.f_blocks);
            uint64_t available_blocks = MIN(usage.f_bavail, free_blocks);
            info.total_bytes = usage.f_blocks * block_size;
            info.free_bytes = free_blocks * block_size;
            info.available_bytes = available_blocks * block_size;
            info.flags |= XMOUNT_CAPACITY_VALID;
        }
        if (usage.f_flags & 1) info.flags |= XMOUNT_READ_ONLY;
    }
    vfs_close(node);
    if (!copy_to_user_pagedir(pagedir, (void *)user_info, &info, sizeof(info))) return (uint64_t)-EFAULT;
    return 0;
}
