#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Actual native USB read/write/removal helpers with CPU and BOT transport seams."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_block_access import function


ROOT = Path(__file__).resolve().parents[1]


class UsbInstallerGuardTests(unittest.TestCase):
    def test_native_write_guard_topology_and_disconnect_lifetime(self):
        with tempfile.TemporaryDirectory(prefix="xj380-usb-guard-") as temporary:
            work = Path(temporary)
            (work / "efi").mkdir()
            (work / "pci").mkdir()
            for name in ("block_source.h", "block_access.h", "efi/installer_handoff.h"):
                shutil.copyfile(ROOT / "OpenXJ380/include" / name, work / name)
            (work / "pci/pci.h").write_text("#pragma once\nstruct pci_device_t {};\n")
            msc = (ROOT / "OpenXJ380/kmod/xhci/usb_msc.cpp").read_text()
            xhci = (ROOT / "OpenXJ380/kmod/xhci/xhci.cpp").read_text()
            runtime = (ROOT / "OpenXJ380/kernel/installer/session_runtime.cpp").read_text()
            device = (ROOT / "OpenXJ380/driver/device.cpp").read_text()
            partition = (ROOT / "OpenXJ380/driver/fs/partition.cpp").read_text()
            core = (ROOT / "OpenXJ380/kmod/xhci/usb_core.cpp").read_text()
            pieces = [function(msc, "static bool usb_msc_source_hardware("),
                      function(msc, "static size_t usb_msc_device_rw("),
                      function(msc, "static void usb_msc_remove("),
                      function(xhci, "int xhci_msc_scsi_rw("),
                      function(runtime, "static int wait_for_usb_source("),
                      function(device, "size_t rw_device("),
                      function(partition, 'extern "C" void partition_device_added('),
                      function(core, "void usb_scan_all_hubs(")]
            source = r'''
#include <block_source.h>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#define XHCI_BUILTIN
constexpr unsigned SCSI_WRITE_16=0x8a, SCSI_READ_16=0x88, SCSI_WRITE_10=0x2a, SCSI_READ_10=0x28;
struct xhci_controller { pci_device_t *pci_dev; };
struct xhci_slot_state;
struct xhci_msc_state {
    bool ready=true, disconnected=false, hardware_read_only=false, boot_source_read_only=false, use_read16=false;
    xhci_slot_state *slot; xhci_controller *controller;
    uint32_t block_size=512, io_lock=0, io_users=0;
    uint64_t block_count=128, device_generation=42;
    int device_id=7; uint8_t interface_number=1;
};
struct xhci_slot_state { xhci_msc_state msc; };
struct usb_hub;
struct usb_device {
    xhci_controller *controller; xhci_slot_state *slot;
    bool is_root_hub=false, quarantined=false; uint8_t port=1;
    usb_hub *parent_hub=nullptr; void *driver_data=nullptr; const char *topology="host-usb";
};
struct usb_hub { usb_device *usbdev; uint8_t interface_number=0; bool registered=true; usb_hub *next=nullptr; };
static usb_hub bootstrap_root{}, bootstrap_child{}, bootstrap_leaf{}, *g_usb_hubs;
static unsigned hub_scans;
static void usb_scan_hub(usb_hub *hub) {
    ++hub_scans;
    if (hub==&bootstrap_root) { bootstrap_child.next=g_usb_hubs; g_usb_hubs=&bootstrap_child; }
    if (hub==&bootstrap_child) { bootstrap_leaf.next=g_usb_hubs; g_usb_hubs=&bootstrap_leaf; }
}
static xhci_msc_state *g_usb_msc_by_drive[256];
static unsigned locked, commands, writes, releases, removals, tombstones;
static unsigned probe_attempts, pending_probes, sleeps, allocations;
static int probe_error;
bool scheduler_is_enabled() { return true; }
void scheduler_sleep_ns(uint64_t value) { assert(!locked && value==20000000); ++sleeps; }
int block_source_match(const XJ_INSTALLER_SOURCE &, BlockExtent *) {
    ++probe_attempts;
    return probe_attempts<=pending_probes ? -ENODEV : probe_error;
}
struct RawDevice {
    int flag; size_t sector_size;
    size_t (*read)(int,uint8_t *,size_t,size_t), (*write)(int,uint8_t *,size_t,size_t);
};
static RawDevice device_ctl[256];
constexpr uint64_t PAGE_SIZE=4096, PTE_PRESENT=1, PTE_WRITEABLE=2;
#define PADDING_UP(value, alignment) (((value)+(alignment)-1)/(alignment)*(alignment))
static uint64_t alloc_frames(size_t) { ++allocations; return 0; }
static void *get_current_directory() { return nullptr; }
static void *driver_phys_to_virt(uint64_t) { return nullptr; }
static void page_map_range(void *,uint64_t,uint64_t,size_t,uint64_t) {}
static void blk_free_bounce(void *,size_t) {}
struct PolicyBoot { uint64_t boot_flags; };
static PolicyBoot *EFI_BC;
static bool partition_runtime_ready=true, last_automount;
static unsigned scans, iso_mounts;
static void iso9660fs_try_automount(size_t) { ++iso_mounts; }
constexpr uint64_t BOOT_FLAG_INSTALLER=1;
static void partition_scan_single_device(size_t, bool automatic) { ++scans; last_automount=automatic; }
static usb_device *disconnect_during_io;
class UsbMscRegistryLock {
public: UsbMscRegistryLock() { assert(!locked); ++locked; }
        ~UsbMscRegistryLock() { --locked; }
};
static void usb_msc_remove(usb_device *);
int xhci_msc_scsi_rw(xhci_controller *, xhci_slot_state *, void *, uint64_t, uint32_t, bool);
void block_source_disconnect(uint32_t id, uint64_t generation) {
    assert(!locked && id==7 && generation==42); ++tombstones;
}
static void delete_device(int id) { assert(!locked && id==7); ++removals; }
static void xhci_release_msc(xhci_slot_state *slot) {
    assert(!locked && !slot->msc.io_users); ++releases;
}
static void printk(const char *, ...) { assert(!locked); }
static void xhci_put_be64(uint8_t *, uint64_t) {}
static void xhci_put_be32(uint8_t *, uint32_t) {}
static void xhci_put_be16(uint8_t *, uint16_t) {}
static int xhci_msc_bot_command(xhci_controller *, xhci_slot_state *, const void *cdb, uint8_t,
                              void *, uint32_t, bool, bool, uint32_t *) {
    assert(!locked); ++commands;
    auto opcode=*static_cast<const uint8_t *>(cdb);
    writes += opcode==SCSI_WRITE_10 || opcode==SCSI_WRITE_16;
    if (disconnect_during_io) {
        auto *device=disconnect_during_io; disconnect_during_io=nullptr; usb_msc_remove(device);
    }
    return 0;
}
'''
            source += "\n".join(pieces)
            source += r'''
int main() {
    g_usb_hubs=&bootstrap_root;
    usb_scan_all_hubs(); assert(hub_scans==3);
    XJ_INSTALLER_SOURCE identity{};
    pending_probes=3;
    assert(!wait_for_usb_source(identity) && sleeps==3 && probe_attempts==4);
    probe_attempts=sleeps=0; pending_probes=1000;
    assert(wait_for_usb_source(identity)==-ENODEV && sleeps==750);
    probe_attempts=sleeps=pending_probes=0; probe_error=-ESTALE;
    assert(wait_for_usb_source(identity)==-ESTALE && !sleeps);
    uint8_t readonly_buffer[512]{};
    device_ctl[5].flag=1; device_ctl[5].sector_size=512;
    assert(!rw_device(5,0,readonly_buffer,1,0) && !allocations);
    assert(!rw_device(-1,0,readonly_buffer,1,0) && !allocations);
    partition_device_added(7); assert(last_automount && scans==1 && iso_mounts==1);
    PolicyBoot boot{BOOT_FLAG_INSTALLER}; EFI_BC=&boot;
    partition_device_added(7); assert(!last_automount && scans==2 && iso_mounts==1);
    boot.boot_flags=0; partition_device_added(7); assert(last_automount && scans==3 && iso_mounts==2);
    pci_device_t pci; xhci_controller controller{&pci}; xhci_slot_state slot;
    slot.msc.slot=&slot; slot.msc.controller=&controller;
    usb_device device{&controller,&slot}; g_usb_msc_by_drive[7]=&slot.msc;
    uint8_t buffer[512]{};
    assert(usb_msc_device_rw(7,buffer,1,0,false)==1 && !slot.msc.io_users && commands==1);
    assert(usb_msc_device_rw(7,buffer,1,0,true)==1 && writes==1);
    slot.msc.boot_source_read_only=true;
    unsigned before=commands;
    assert(!usb_msc_device_rw(7,buffer,1,0,true) && commands==before);
    assert(xhci_msc_scsi_rw(&controller,&slot,buffer,0,1,true)==-EROFS && commands==before);
    assert(usb_msc_device_rw(7,buffer,1,0,false)==1);
    usb_msc_remove(&device);
    assert(device.quarantined && !g_usb_msc_by_drive[7] && tombstones==1 && !releases);
    assert(!usb_msc_device_rw(7,buffer,1,0,false));
    assert(xhci_msc_scsi_rw(&controller,&slot,buffer,0,1,false)==-ENODEV);
    slot.msc.disconnected=false; slot.msc.boot_source_read_only=false;
    device.quarantined=false; g_usb_msc_by_drive[7]=&slot.msc;
    disconnect_during_io=&device;
    assert(usb_msc_device_rw(7,buffer,1,0,false)==1);
    assert(device.quarantined && !slot.msc.io_users && !releases);
    slot.msc.disconnected=false; device.quarantined=false; g_usb_msc_by_drive[7]=&slot.msc;
    usb_msc_remove(&device);
    assert(!device.quarantined && releases==1);
    usb_device root{&controller,&slot}; root.is_root_hub=true;
    usb_hub root_hub{&root,0}; usb_device hub{&controller,&slot}; hub.parent_hub=&root_hub; hub.port=3;
    usb_hub downstream{&hub,2}; device.parent_hub=&downstream; device.port=4;
    BlockSourceHardware hardware;
    assert(usb_msc_source_hardware(&device,hardware));
    assert(hardware.usb_depth==2 && hardware.usb_ports[0]==2 && hardware.usb_ports[1]==3);
    assert(hardware.usb_interfaces[0]==2 && hardware.usb_interfaces[1]==1);
    assert(!hardware.read_only && !hardware.usb_source_guard && hardware.bytes==65536);
    return 0;
}
'''
            (work / "guard.cpp").write_text(source)
            binary = work / "guard"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-Wno-missing-field-initializers", "-O1", "-g", "-fsanitize=address,undefined",
                            "-I", str(work), str(work / "guard.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
