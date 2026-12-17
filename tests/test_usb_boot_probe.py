#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Actual bootstrap rescan policy and frozen native probe observations."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

from test_block_access import function


ROOT = Path(__file__).resolve().parents[1]


class UsbBootProbeTests(unittest.TestCase):
    def test_late_connection_timeout_and_probe_snapshot(self):
        implementation = (ROOT / "OpenXJ380/kmod/xhci/xhci.cpp").read_text()
        source = r'''
#pragma pack(push, 1)
#include <usb_boot_diagnostics.h>
struct PackingSentinel { uint8_t byte; uint64_t wide; };
#pragma pack(pop)
static_assert(sizeof(PackingSentinel)==9, "diagnostic header must restore caller packing");
static_assert(sizeof(UsbBootProbe)==56 && sizeof(UsbBootDiagnostics)==144,
              "diagnostic layout must not inherit caller packing");
#include <efi/installer_handoff.h>
#include <efi/root_binding.h>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
struct Port { uint32_t portsc; };
struct Op { uint32_t usb_cmd, usb_sts; };
struct Pci { uint16_t segment; uint8_t bus, slot, func; };
struct xhci_controller { unsigned num_ports; Port *ports; Op *op; Pci *pci_dev; };
struct Descriptor { uint16_t idVendor, idProduct; };
struct xhci_slot_state {
    Descriptor device_desc; uint8_t active_iface_class, active_iface_subclass, active_iface_protocol;
};
struct usb_setup_packet { uint8_t bmRequestType, bRequest; uint16_t wValue, wIndex, wLength; };
static xhci_controller *g_boot_probe_controller;
static UsbBootDiagnostics g_boot_probe;
static bool g_boot_probe_valid, g_boot_probe_capture;
constexpr unsigned XHCI_PORTSC_CCS=1, BOOT_FLAG_INSTALLER_HANDOFF=1, BOOT_FLAG_INSTALLER=2, BOOT_FLAG_BOUND_ROOT=4;
using Source=XJ_INSTALLER_SOURCE;
struct Handoff { Source source; };
struct Boot { unsigned boot_flags=3; Handoff installer_handoff; XJ_ROOT_BINDING root_binding{}; };
static Boot *EFI_BC;
struct BlockExtent {};
static unsigned matches, root_matches, scans, delays, ready_after;
static int match_error;
static uint64_t clock_ns;
static bool frozen_clock;
static uint32_t xhci_read32(volatile const uint32_t *value) { return *value; }
template<class... Args> static void write_serial_fmt_heapless(const char *, Args...) {}
static int block_source_match(const Source &, BlockExtent *) {
    ++matches;
    return scans < ready_after ? -ENODEV : match_error;
}
static uint64_t nanoTime() { return clock_ns; }
static void delay_ms_hp(uint64_t ms) {
    assert(ms==100); ++delays;
    if (!frozen_clock) clock_ns+=ms*1000000;
}
static void usb_scan_all_hubs() { ++scans; }
namespace boot_debug { static void root_status(const char *,int,uint64_t,uint64_t) {} }
static bool partition_boot_disk_present(const XJ_ROOT_BINDING *) { ++root_matches; return scans>=ready_after; }
static Source source_identity()
{
    const uint8_t path[]={2,1,12,0,0xd0,0x41,3,0x0a,0,0,0,0,
                          1,1,6,0,0,5,3,5,6,0,2,0,0x7f,0xff,4,0};
    XJ_INSTALLER_PATH_INFO parsed;
    assert(xj_installer_parse_device_path(path,sizeof(path),&parsed)==XJ_INSTALLER_SOURCE_SUPPORTED);
    auto source=parsed.identity;
    source.pci[0].bus=3;
    source.physical_block_size=source.volume_block_size=512;
    source.physical_bytes=source.volume_bytes=512ULL<<20;
    assert(xj_installer_source_valid(&source));
    return source;
}
static XJ_ROOT_BINDING root_identity()
{
    XJ_ROOT_BINDING binding{};
    memcpy(binding.bytes,"XJROOT01",8);
    binding.bytes[8]=2; binding.bytes[12]=96;
    binding.bytes[16]=1; binding.bytes[32]=2; binding.bytes[48]=3;
    binding.bytes[64]=4; binding.bytes[80]=5;
    uint32_t crc=xj_root_binding_crc32c(binding.bytes,92);
    for (unsigned i=0;i<4;++i) binding.bytes[92+i]=crc>>(8*i);
    assert(xj_root_binding_valid(&binding));
    return binding;
}
'''
        for name in ("static bool xhci_bound_boot(", "static void xhci_boot_init(", "static void xhci_boot_publish(",
                     "void xhci_boot_stage(", "void xhci_boot_result(",
                     "void xhci_boot_device(", "static void xhci_boot_transfer_error(", "void xhci_boot_scsi(",
                     "bool xhci_boot_diagnostics(", "static void xhci_wait_bound_root(", "static void xhci_wait_boot_source("):
            source += function(implementation, name) + "\n"
        source += r'''
int main()
{
    Boot boot;
    EFI_BC=&boot;
    for (unsigned scenario=0; scenario!=8; ++scenario)
    {
        boot=Boot{}; boot.installer_handoff.source=source_identity(); EFI_BC=&boot;
        matches=scans=delays=0; ready_after=3; match_error=0; clock_ns=0; frozen_clock=false;
        if (scenario==0) EFI_BC=nullptr;
        if (scenario==1) boot.boot_flags=0;
        if (scenario==2) boot.installer_handoff.source.transport=1;
        if (scenario==3) boot.installer_handoff.source.status=XJ_INSTALLER_SOURCE_MALFORMED;
        if (scenario==5) ready_after=100;
        if (scenario==6) { ready_after=0; match_error=-EEXIST; }
        if (scenario==7) { ready_after=100; frozen_clock=true; }
        xhci_wait_boot_source();
        if (scenario<4) assert(!matches && !scans && !delays);
        else if (scenario==4) assert(matches==4 && scans==3 && delays==3);
        else if (scenario==6) assert(matches==1 && !scans && !delays);
        else assert(matches==15 && scans==15 && delays==15);
    }
    for (unsigned scenario=0; scenario!=7; ++scenario)
    {
        boot=Boot{}; boot.boot_flags=BOOT_FLAG_BOUND_ROOT; boot.root_binding=root_identity(); EFI_BC=&boot;
        matches=root_matches=scans=delays=0; ready_after=3; clock_ns=0; frozen_clock=false;
        if (scenario==0) ready_after=0; // An already present SATA/NVMe/USB root incurs no delay.
        if (scenario==2) ready_after=100;
        if (scenario==3) { ready_after=100; frozen_clock=true; }
        if (scenario==4) boot.root_binding.bytes[92]^=1;
        if (scenario==5) boot.boot_flags=0;
        if (scenario==6) { boot.boot_flags|=BOOT_FLAG_INSTALLER|BOOT_FLAG_INSTALLER_HANDOFF;
                          boot.installer_handoff.source=source_identity(); match_error=0; }
        xhci_wait_boot_source();
        if (scenario==0) assert(root_matches==1 && !scans && !delays);
        if (scenario==1) assert(root_matches==4 && scans==3 && delays==3);
        if (scenario==2 || scenario==3) assert(root_matches==16 && scans==15 && delays==15);
        if (scenario==4 || scenario==5) assert(!root_matches && !matches && !scans && !delays);
        if (scenario==6) assert(!root_matches && matches==4 && scans==3 && delays==3);
        else assert(!matches);
    }
    Port ports[4]={{1},{0},{0xc03},{0}};
    Op op{1,0}; Pci pci{0,3,5,0};
    xhci_controller controller{4,ports,&op,&pci}, other{4,ports,&op,&pci};
    for (unsigned scenario=0; scenario!=6; ++scenario)
    {
        boot=Boot{}; boot.installer_handoff.source=source_identity(); EFI_BC=&boot; pci.bus=3;
        g_boot_probe={}; g_boot_probe_valid=g_boot_probe_capture=false; g_boot_probe_controller=nullptr;
        if (scenario==0) EFI_BC=nullptr;
        if (scenario==1) boot.boot_flags=0;
        if (scenario==2) boot.installer_handoff.source.status=XJ_INSTALLER_SOURCE_MALFORMED;
        if (scenario==3) boot.installer_handoff.source.transport=1;
        if (scenario==4) pci.bus=4;
        xhci_boot_init(&controller);
        assert(g_boot_probe_valid==(scenario==5));
        assert(g_boot_probe_capture==g_boot_probe_valid);
    }
    assert(g_boot_probe.expected_port==3 && g_boot_probe.expected.port==3);
    assert(g_boot_probe.expected.stage==UsbBootStage::PortConnect && g_boot_probe.expected.result==-ENODEV);
    assert(g_boot_probe_controller==&controller);
    xhci_boot_stage(&other,3,UsbBootStage::PortReset);
    assert(!g_boot_probe.last.port);
    xhci_boot_stage(&controller,3,UsbBootStage::PortReset);
    xhci_boot_stage(&controller,3,UsbBootStage::Descriptor8);
    usb_setup_packet setup{0x80,6,0x100,0,8};
    xhci_boot_transfer_error(&controller,0,true,&setup);
    xhci_boot_transfer_error(&controller,4,false);
    xhci_boot_result(&controller,-EIO);
    assert(g_boot_probe.expected.port==3 && g_boot_probe.expected.timed_out==1);
    assert(g_boot_probe.expected.request==6 && g_boot_probe.expected.transfer_bytes==8);
    xhci_slot_state slot{{0x1234,0x5678},8,6,0x50};
    xhci_boot_device(&controller,&slot);
    xhci_boot_stage(&controller,3,UsbBootStage::MscReady);
    xhci_boot_scsi(&controller,0,1);
    xhci_boot_result(&controller,-EIO);
    xhci_boot_stage(&controller,1,UsbBootStage::DriverProbe);
    UsbBootDiagnostics result;
    assert(xhci_boot_diagnostics(&result));
    assert(result.ports==4 && result.connected==2 && result.connected_mask==5 && result.expected_portsc==0xc03);
    assert(result.expected.vendor==0x1234 && result.expected.product==0x5678);
    assert(result.expected.interface_protocol==0x50 && result.expected.scsi_status==1 && result.expected.result==-EIO);
    assert(!std::strcmp(usb_boot_stage_name(result.expected.stage),"msc-ready"));
    g_boot_probe_capture=false;
    xhci_boot_stage(&controller,3,UsbBootStage::PortReset);
    assert(g_boot_probe.expected.stage==UsbBootStage::MscReady);
    g_boot_probe_controller=nullptr;
    assert(xhci_boot_diagnostics(&result) && result.connected==2);
    assert(!xhci_boot_diagnostics(nullptr));
    boot.boot_flags=BOOT_FLAG_BOUND_ROOT; boot.root_binding=root_identity();
    g_boot_probe={}; g_boot_probe_valid=g_boot_probe_capture=false; g_boot_probe_controller=nullptr;
    xhci_boot_init(&controller);
    assert(g_boot_probe_valid && g_boot_probe_capture && g_boot_probe_controller==&controller);
    xhci_boot_init(&other);
    assert(g_boot_probe_controller==&controller); // Observations grant no source-selection authority.
    xhci_boot_stage(&controller,3,UsbBootStage::Address);
    xhci_boot_result(&controller,-ETIMEDOUT);
    assert(xhci_boot_diagnostics(&result));
    assert(result.last.port==3 && result.last.first_error==-ETIMEDOUT);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-usb-boot-probe-") as temporary:
            work = Path(temporary)
            shutil.copyfile(ROOT / "include/usb_boot_diagnostics.h", work / "usb_boot_diagnostics.h")
            (work / "efi").mkdir()
            shutil.copyfile(ROOT / "include/efi/installer_handoff.h", work / "efi/installer_handoff.h")
            shutil.copyfile(ROOT / "OpenXJ380/include/efi/root_binding.h", work / "efi/root_binding.h")
            path, binary = work / "probe.cpp", work / "probe"
            path.write_text(source)
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-g", "-O1", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-I", str(work), str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


if __name__ == "__main__":
    unittest.main()
