#pragma once
// SPDX-License-Identifier: Apache-2.0
// Kernel boundary stubs; both harnesses compile the complete production driver.
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

static uint8_t               inb(uint16_t);
static uint16_t              inw(uint16_t);
static void                  outb(uint16_t, uint8_t);
static void                  outw(uint16_t, uint16_t);
static void                  insw(uint16_t, void *, unsigned long);
static void                  outsw(uint16_t, const void *, unsigned long);
inline std::atomic<uint64_t> host_clock{0};
inline bool                  host_stopped_clock = false;
inline uint64_t              nanoTime()
{
    return host_stopped_clock ? 0 : host_clock.fetch_add(1000000);
}
inline void write_serial_fmt(const char *, ...) {}
inline void try_write_serial_fmt(const char *, ...) {}
inline void write_serial_string(const char *) {}
inline void empty() {}

inline bool                  host_runtime    = false;
inline thread_local bool     host_interrupts = true, host_schedulable = true;
inline thread_local unsigned host_pins = 0, host_locks = 0;
inline std::atomic<unsigned> host_lock_entries{0};
inline void                 *get_current_task()
{
    return host_runtime ? reinterpret_cast<void *>(1) : nullptr;
}
inline bool scheduler_global_enabled()
{
    return host_runtime;
}
inline bool scheduler_is_enabled()
{
    return host_schedulable;
}
inline bool are_interrupts_enabled()
{
    return host_interrupts;
}
class KernelOperationScope {
  public:
    KernelOperationScope()
    {
        ++host_pins;
    }
    ~KernelOperationScope()
    {
        assert(host_pins);
        --host_pins;
    }
};
struct mutex_t
{
    unsigned index;
};
inline std::mutex host_mutexes[32];
inline unsigned   host_mutex_count = 0;
inline void       mutex_create(mutex_t *value, bool)
{
    value->index = host_mutex_count++ % 32;
}
inline int mutex_lock(mutex_t *value)
{
    assert(host_pins && host_schedulable && host_interrupts);
    host_mutexes[value->index].lock();
    ++host_locks;
    ++host_lock_entries;
    return 0;
}
inline int mutex_unlock(mutex_t *value)
{
    assert(host_pins && host_locks);
    --host_locks;
    host_mutexes[value->index].unlock();
    return 0;
}

using pollf                     = int (*)(size_t);
using mapf                      = void *(*)(int, void *, size_t);
constexpr unsigned DEVICE_BLOCK = 0;
struct device_t
{
    size_t (*read)(int, uint8_t *, size_t, size_t);
    size_t (*write)(int, uint8_t *, size_t, size_t);
    int (*ioctl)(device_t *, size_t, void *);
    pollf    poll;
    mapf     map;
    uint64_t size, sector_size, max_size, vdiskid;
    unsigned type, flag;
    char     drive_name[50];
};
inline std::vector<device_t> host_devices;
inline std::vector<bool>     host_durable;
inline int                   regist_device(const char *, device_t value)
{
    value.vdiskid = host_devices.size();
    host_devices.push_back(value);
    host_durable.push_back(false);
    return int(value.vdiskid);
}
inline int regist_durable_block_device(const char *path, device_t value)
{
    int id              = regist_device(path, value);
    host_durable.back() = true;
    return id;
}
inline device_t *get_device(size_t id)
{
    return id < host_devices.size() ? &host_devices[id] : nullptr;
}
struct vfs_node
{
};
using vfs_node_t = vfs_node *;
inline vfs_node   host_root;
inline vfs_node_t devfs_root = &host_root;
constexpr size_t  IOBLKSYNC  = 0x5461;

constexpr unsigned PCI_DEVICE_MAX = 256, PCI_CONF_COMMAND = 4, PCI_COMMAND_IO = 1;
struct pci_device_op_t
{
    uint32_t (*read)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
};
struct pci_device_t
{
    uint32_t         class_code;
    uint8_t          header_type;
    uint16_t         segment;
    uint8_t          bus, slot, func;
    pci_device_op_t *op;
};
inline pci_device_t *pci_devices[PCI_DEVICE_MAX];
inline uint32_t      host_pci_count = 0;
inline uint32_t      get_pci_num()
{
    return host_pci_count;
}
constexpr unsigned XJ_INSTALLER_SOURCE_IDE = 3;
struct BlockSourceHardware
{
    pci_device_t *controller;
    unsigned      transport, block_size;
    uint64_t      bytes;
    bool          read_only;
    uint8_t       ide_channel, ide_unit;
};
inline std::vector<BlockSourceHardware> host_sources;
inline int                              block_source_register(uint32_t device, const BlockSourceHardware &source)
{
    assert(device < host_devices.size() && source.controller && source.ide_channel <= 1 && source.ide_unit <= 1);
    host_sources.push_back(source);
    return 0;
}
struct BlockExtent
{
    uint32_t physical_device;
};
struct WsodDiskTarget
{
    unsigned transport;
    void    *disk;
};
