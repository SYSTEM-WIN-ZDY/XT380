// SPDX-License-Identifier: Apache-2.0
// Read-only, RAM-backed device discovery for the one registered render node.
// Only its owned /sys/dev/char/226:128 subtree is published. Existing sysfs
// namespaces and the native compositor remain under their original owners.
#include <fs/vfs/vfs.h>
#include <graphics/gpu_platform.h>
#include <proto.hpp>
#include <user/permissions.h>

namespace {
struct Entry
{
    const char *text;
} entries[16];
char       values[7][192];
int        discovery_fsid;
vfs_node_t published_root;
unsigned   entry_count;

int readonly_error()
{
    permissions_set_file_error(EROFS);
    return -EROFS;
}

errno_t invalid_mount(const char *, vfs_node_t)
{
    return -ENODEV;
}
void   ignored(void *) {}
void   ignored_open(void *, const char *, vfs_node_t) {}
size_t read_text(void *opaque, void *output, size_t offset, size_t bytes)
{
    const char *text   = static_cast<Entry *>(opaque)->text;
    size_t      length = text ? strlen(text) : 0;
    if (offset >= length) return 0;
    if (bytes > length - offset) bytes = length - offset;
    memcpy(output, text + offset, bytes);
    return bytes;
}
size_t invalid_write(void *, const void *, size_t, size_t)
{
    readonly_error();
    return size_t(-1);
}
size_t read_link(vfs_node_t node, void *output, size_t offset, size_t bytes)
{
    return read_text(node->handle, output, offset, bytes);
}
errno_t invalid_mk(void *, const char *, vfs_node_t)
{
    return readonly_error();
}
errno_t stat_node(void *, vfs_node_t)
{
    return 0;
}
errno_t invalid_ioctl(void *, size_t, void *)
{
    return -ENOTTY;
}
vfs_node_t invalid_dup(vfs_node_t)
{
    return NULL;
}
errno_t poll_node(void *, size_t events)
{
    return events & 5;
}
void *invalid_map(void *, void *, size_t, size_t, size_t, size_t)
{
    return NULL;
}
void invalid_resize(void *, uint64_t)
{
    readonly_error();
}
errno_t invalid_delete(void *, vfs_node_t)
{
    return readonly_error();
}
errno_t invalid_rename(void *, const char *)
{
    return readonly_error();
}

vfs_callback callbacks = {.mount    = invalid_mount,
                          .unmount  = ignored,
                          .open     = ignored_open,
                          .close    = ignored,
                          .read     = read_text,
                          .write    = invalid_write,
                          .readlink = read_link,
                          .mkdir    = invalid_mk,
                          .mkfile   = invalid_mk,
                          .link     = invalid_mk,
                          .symlink  = invalid_mk,
                          .stat     = stat_node,
                          .ioctl    = invalid_ioctl,
                          .dup      = invalid_dup,
                          .poll     = poll_node,
                          .map      = invalid_map,
                          .resize   = invalid_resize,
                          .del      = invalid_delete,
                          .rename   = invalid_rename};

int directory(const char *path)
{
    auto *node = vfs_open(path);
    if (!node) return vfs_mkdir_mode(path, 0755, 0, 0) ? -EIO : 0;
    int result = node->type == file_dir ? 0 : -ENOTDIR;
    vfs_close(node);
    return result;
}

vfs_node_t make_node(vfs_node_t parent, const char *name, unsigned type, const char *text, vfs_node_t stable_root)
{
    if (entry_count == sizeof(entries) / sizeof(entries[0])) return NULL;
    auto *node = vfs_node_alloc(parent, name);
    if (!node) return NULL;
    Entry *entry = &entries[entry_count++];
    entry->text  = text;
    node->type   = type;
    node->mode   = type == file_dir ? 0555 : 0444;
    node->handle = entry;
    node->fsid   = discovery_fsid;
    node->root   = stable_root;
    node->size   = text ? strlen(text) : 0;
    if (parent) ++node->refcount; // Cached name and permanent immutable backend pin.
    return node;
}
} // namespace

int gfx_render_publish_info(const GpuPciDevice &pci)
{
    if (published_root) return 0;
    const char *paths[] = {"/sys", "/sys/dev", "/sys/dev/char", "/sys/dev/char/226:128"};
    for (const char *path : paths)
        if (int result = directory(path)) return result;
    vfs_node_t mountpoint = vfs_open("/sys/dev/char/226:128");
    if (!mountpoint) return -ENOENT;
    int result = vfs_regist_checked("drminfo", &callbacks, -1, 0x62656572, &discovery_fsid);
    if (result)
    {
        vfs_close(mountpoint);
        return result;
    }
    vfs_set_managed_lifetime(discovery_fsid, true);
    vfs_set_readonly(discovery_fsid, true);
    vfs_set_unmount_quiescence(discovery_fsid, true);
    vfs_set_reject_overmount(discovery_fsid, true);
    uint32_t subsystem = gpu_pci_read32(&pci, 0x2c);
    snprintf(values[0], sizeof(values[0]), "0x%04x\n", pci.vendor);
    snprintf(values[1], sizeof(values[1]), "0x%04x\n", pci.device);
    snprintf(values[2], sizeof(values[2]), "0x%04x\n", subsystem & 0xffff);
    snprintf(values[3], sizeof(values[3]), "0x%04x\n", subsystem >> 16);
    snprintf(values[4], sizeof(values[4]), "0x%02x\n", pci.revision);
    snprintf(values[5], sizeof(values[5]), "PCI_SLOT_NAME=%04x:%02x:%02x.%u\nPCI_ID=%04X:%04X\n", pci.segment, pci.bus,
             pci.slot, pci.function, pci.vendor, pci.device);
    snprintf(values[6], sizeof(values[6]), "0x%06x\n", pci.class_code);
    auto *prepared = make_node(NULL, "226:128", file_dir, NULL, mountpoint);
    auto *device   = prepared ? make_node(prepared, "device", file_dir, NULL, mountpoint) : NULL;
    bool  complete =
        device && make_node(device, "drm", file_dir, NULL, mountpoint) &&
        make_node(prepared, "uevent", file_none, "MAJOR=226\nMINOR=128\nDEVNAME=dri/renderD128\n", mountpoint) &&
        make_node(prepared, "dev", file_none, "226:128\n", mountpoint) &&
        make_node(device, "subsystem", file_symlink, "/sys/bus/pci", mountpoint) &&
        make_node(device, "uevent", file_none, values[5], mountpoint);
    const char *names[] = {"vendor", "device", "subsystem_vendor", "subsystem_device", "revision", "class"};
    for (unsigned index = 0; complete && index < sizeof(names) / sizeof(names[0]); ++index)
        complete = make_node(device, names[index], file_none, values[index == 5 ? 6 : index], mountpoint);
    if (!complete) return -ENOMEM; // Preserve private allocations; no partially published mount.
    for (list_t link = prepared->child; link; link = link->next)
        static_cast<vfs_node_t>(link->data)->parent = mountpoint;
    for (unsigned attempt = 0; attempt < 100; ++attempt)
    {
        result = vfs_publish_readonly_mount(mountpoint, prepared);
        if (result != -EBUSY) break;
        gpu_sleep_ns(1000000);
    }
    if (result) return result;
    free(prepared->name);
    free(prepared);
    published_root = mountpoint; // Permanent owner; refuse accidental unmount/overmount.
    write_serial_fmt("render DRM: PCI discovery %04x:%02x:%02x.%u vendor=%04x device=%04x\n", pci.segment, pci.bus,
                     pci.slot, pci.function, pci.vendor, pci.device);
    return 0;
}
