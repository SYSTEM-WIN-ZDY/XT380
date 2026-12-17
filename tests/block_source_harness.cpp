// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <block_source.h>
#include <pci/mcfg.h>

enum TaskStatus { RUNNING, WAIT, DEATH, OUT };
struct Task { uint64_t tid; TaskStatus status = RUNNING; } task{1};
using tcb_t = Task *;
tcb_t get_current_task() { return &task; }
bool scheduler_task_referenced(tcb_t) { return false; }
static unsigned host_lock_depth;
#include "block_access_host.inc"

static uint32_t bridge_buses = 0x00030300;
static uint32_t bridge_class = 0x06040000;
static uint32_t bridge_header = 0x00010000;
static unsigned config_reads;
static uint32_t host_config(uint32_t bus, uint32_t device, uint32_t function, uint32_t segment, uint32_t offset)
{
    assert(!host_lock_depth);
    ++config_reads;
    if (bus == 0 && device == 1 && function == 0 && segment == 0)
    {
        if (offset == 0) return 0x12348086;
        if (offset == 8) return bridge_class;
        if (offset == 12) return bridge_header;
        if (offset == 24) return bridge_buses;
    }
    return 0xffffffff;
}
pci_device_op_t pci_device_op{host_config, nullptr}, pcie_device_op{host_config, nullptr};
MCFG_ENTRY *mcfg_entries[PCI_MCFG_MAX_ENTRIES_LEN];
uint64_t mcfg_entries_len;
#include "block_source_host.inc"

static void put16(std::vector<uint8_t> &p, size_t at, uint16_t value)
{
    p[at] = uint8_t(value); p[at + 1] = uint8_t(value >> 8);
}
static void put32(std::vector<uint8_t> &p, size_t at, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) p[at + i] = uint8_t(value >> (i * 8));
}
static void put64(std::vector<uint8_t> &p, size_t at, uint64_t value)
{
    for (unsigned i = 0; i < 8; ++i) p[at + i] = uint8_t(value >> (i * 8));
}
static size_t node(std::vector<uint8_t> &p, uint8_t type, uint8_t subtype, unsigned bytes)
{
    size_t start = p.size(); p.resize(start + bytes);
    p[start] = type; p[start + 1] = subtype; put16(p, start + 2, uint16_t(bytes)); return start;
}
static std::vector<uint8_t> device_path(unsigned transport = XJ_INSTALLER_SOURCE_AHCI,
                                        unsigned volume = XJ_INSTALLER_VOLUME_HD, bool bridge = false)
{
    std::vector<uint8_t> p;
    size_t at = node(p, 2, 1, 12); put32(p, at + 4, 0x0a0341d0);
    if (bridge) { at = node(p, 1, 1, 6); p[at + 5] = 1; }
    at = node(p, 1, 1, 6); p[at + 4] = 2; p[at + 5] = 5;
    if (transport == XJ_INSTALLER_SOURCE_AHCI)
    { at = node(p, 3, 0x12, 10); put16(p, at + 4, 4); put16(p, at + 6, 0xffff); }
    else if (transport == XJ_INSTALLER_SOURCE_NVME)
    { at = node(p, 3, 0x17, 16); put32(p, at + 4, 7); put64(p, at + 8, 0x123456789abcdef0ULL); }
    else if (transport == XJ_INSTALLER_SOURCE_USB)
    { at = node(p, 3, 5, 6); p[at + 4] = 2; p[at + 5] = 1; }
    else { at = node(p, 3, 1, 8); p[at + 4] = 1; p[at + 5] = 1; }
    if (volume == XJ_INSTALLER_VOLUME_HD)
    {
        at = node(p, 4, 1, 42); put32(p, at + 4, 1); put64(p, at + 8, 2048); put64(p, at + 16, 4096);
        p[at + 40] = 2; p[at + 41] = 2;
    }
    else if (volume == XJ_INSTALLER_VOLUME_CD)
    { at = node(p, 4, 2, 24); put64(p, at + 8, 32); put64(p, at + 16, 1024); }
    node(p, 0x7f, 0xff, 4);
    return p;
}
static XJ_INSTALLER_SOURCE source(unsigned transport = XJ_INSTALLER_SOURCE_AHCI,
                                  unsigned volume = XJ_INSTALLER_VOLUME_HD, bool bridge = false)
{
    auto path = device_path(transport, volume, bridge);
    XJ_INSTALLER_PATH_INFO info;
    assert(xj_installer_parse_device_path(path.data(), path.size(), &info) == XJ_INSTALLER_SOURCE_SUPPORTED);
    auto result = info.identity;
    result.pci[result.pci_count - 1].bus = 3;
    result.physical_block_size = volume == XJ_INSTALLER_VOLUME_CD ? 2048 : 512;
    result.volume_block_size = result.physical_block_size;
    result.physical_bytes = 512ULL << 20;
    result.volume_offset = info.media_start * result.physical_block_size;
    result.volume_bytes = volume == XJ_INSTALLER_VOLUME_WHOLE ? result.physical_bytes :
                          info.media_blocks * result.physical_block_size;
    if (volume == XJ_INSTALLER_VOLUME_CD) result.flags = XJ_INSTALLER_SOURCE_READ_ONLY;
    assert(xj_installer_source_valid(&result));
    return result;
}
static pci_device_t controller;
static BlockSourceHardware hardware(const XJ_INSTALLER_SOURCE &s)
{
    controller = {};
    const auto &leaf = s.pci[s.pci_count - 1];
    controller.segment = leaf.segment; controller.bus = leaf.bus;
    controller.slot = leaf.device; controller.func = leaf.function; controller.op = &pci_device_op;
    controller.class_code = s.transport == XJ_INSTALLER_SOURCE_AHCI ? 0x010601 :
                            (s.transport == XJ_INSTALLER_SOURCE_NVME ? 0x010802 :
                            (s.transport == XJ_INSTALLER_SOURCE_USB ? 0x0c0330 : 0x01018a));
    BlockSourceHardware h{};
    h.controller = &controller; h.transport = s.transport; h.block_size = s.physical_block_size;
    h.bytes = s.physical_bytes; h.read_only = (s.flags & XJ_INSTALLER_SOURCE_READ_ONLY) != 0;
    h.sata_port = s.sata_port; h.sata_multiplier = s.sata_multiplier; h.lun = s.lun;
    h.ide_channel = s.ide_channel; h.ide_unit = s.ide_unit; h.nvme_namespace = s.nvme_namespace;
    memcpy(h.nvme_eui64, s.nvme_eui64, 8);
    if (s.transport == XJ_INSTALLER_SOURCE_USB)
    {
        XJ_INSTALLER_PATH_INFO parsed;
        assert(xj_installer_parse_device_path(s.path, s.path_bytes, &parsed) == XJ_INSTALLER_SOURCE_SUPPORTED);
        h.usb_depth = parsed.usb_depth;
        memcpy(h.usb_ports, parsed.usb_ports, sizeof(h.usb_ports));
        memcpy(h.usb_interfaces, parsed.usb_interfaces, sizeof(h.usb_interfaces));
    }
    return h;
}
static void whole(unsigned id, uint64_t bytes)
{
    assert(block_access_register_whole(id, bytes, false) == 0);
    assert(block_access_publish_device(id, block_access_generation(id)) == 0);
}
static XJ_INSTALLER_HANDOFF handoff()
{
    XJ_INSTALLER_HANDOFF h{};
    h.magic = XJ_INSTALLER_HANDOFF_MAGIC; h.version = XJ_INSTALLER_HANDOFF_VERSION; h.bytes = sizeof(h);
    h.root_format = XJ_INSTALLER_FORMAT_PAK1; h.system_profile = XJ_INSTALLER_PROFILE_EXT4_PAK2;
    h.root = {0x100000, 4097, 2}; h.system = {0x200000, 8192, 2};
    h.loader_image_physical = 0x300000; h.loader_image_bytes = 4096;
    h.source = source(); assert(xj_installer_handoff_valid(&h)); return h;
}
static void path_case(const std::string &which)
{
    auto p = device_path();
    if (which == "path_truncated") p.resize(p.size() - 1);
    else if (which == "path_length_zero") put16(p, 20, 0);
    else if (which == "path_length_overflow") put16(p, 20, 0xffff);
    else if (which == "path_multi_instance") p[p.size() - 3] = 1;
    else if (which == "path_usb") p[19] = 5;
    else if (which == "path_raid_vendor") p[18] = 1, p[19] = 4;
    else if (which == "path_network") p[19] = 11;
    else if (which == "path_pmp") put16(p, 24, 1);
    else if (which == "path_sata_zero") put16(p, 24, 0);
    else if (which == "path_lun") put16(p, 26, 1);
    else if (which == "path_bad_function") p[16] = 8;
    else if (which == "path_bad_device") p[17] = 32;
    else if (which == "path_root_uid_is_not_segment") { put32(p, 8, 0x7fffffff); }
    else if (which == "path_bad_root") put32(p, 4, 0x1234);
    else if (which == "path_zero_partition") put32(p, 32, 0);
    else if (which == "path_zero_media_blocks") put64(p, 44, 0);
    else if (which == "path_nested_media")
    { p.resize(p.size() - 4); auto at = node(p, 4, 2, 24); put64(p, at + 8, 1); put64(p, at + 16, 1); node(p, 127, 255, 4); }
    else if (which == "path_too_many_pci")
    { p = {2, 1, 12, 0, 0xd0, 0x41, 3, 10, 0, 0, 0, 0}; for (unsigned i = 0; i < 17; ++i) node(p, 1, 1, 6); }
    else if (which == "path_nvme_nsid_zero") { p = device_path(XJ_INSTALLER_SOURCE_NVME); put32(p, 22, 0); }
    else if (which == "path_atapi_unit") { p = device_path(XJ_INSTALLER_SOURCE_IDE); p[23] = 2; }
    else assert(false);
    XJ_INSTALLER_PATH_INFO info;
    auto result = xj_installer_parse_device_path(p.data(), p.size(), &info);
    if (which == "path_sata_zero")
        assert(result == XJ_INSTALLER_SOURCE_SUPPORTED && info.identity.sata_multiplier == 0);
    else if (which == "path_root_uid_is_not_segment") assert(result == XJ_INSTALLER_SOURCE_SUPPORTED && !info.identity.pci[0].segment);
    else assert(result != XJ_INSTALLER_SOURCE_SUPPORTED);
}
static void usb_case(const std::string &which)
{
    auto s = source(XJ_INSTALLER_SOURCE_USB);
    if (which == "usb_hub" || which == "usb_lun0" || which == "usb_bad_lun" ||
        which == "usb_deep" || which == "usb_bad_order")
    {
        auto path = device_path(XJ_INSTALLER_SOURCE_USB);
        const std::vector<uint8_t> hub = {3, 5, 6, 0, 3, 0};
        if (which == "usb_hub") path.insert(path.begin() + 24, hub.begin(), hub.end());
        else if (which == "usb_deep")
            for (unsigned i = 0; i < XJ_INSTALLER_USB_DEPTH_MAX; ++i)
                path.insert(path.begin() + 24, hub.begin(), hub.end());
        else
        {
            path.insert(path.begin() + 24, {3, 0x11, 5, 0, uint8_t(which == "usb_bad_lun")});
            if (which == "usb_bad_order") path.insert(path.begin() + 29, hub.begin(), hub.end());
        }
        XJ_INSTALLER_PATH_INFO parsed;
        auto status = xj_installer_parse_device_path(path.data(), path.size(), &parsed);
        if (which == "usb_bad_lun" || which == "usb_deep" || which == "usb_bad_order")
        {
            assert(status != XJ_INSTALLER_SOURCE_SUPPORTED);
            return;
        }
        auto old = s;
        s = parsed.identity;
        s.pci[s.pci_count - 1].bus = 3;
        s.physical_block_size = s.volume_block_size = 512;
        s.physical_bytes = old.physical_bytes;
        s.volume_offset = parsed.media_start * 512;
        s.volume_bytes = parsed.media_blocks * 512;
        assert(xj_installer_source_valid(&s));
    }
    if (which == "usb_readonly") s.flags = XJ_INSTALLER_SOURCE_READ_ONLY;
    auto h = hardware(s);
    assert(block_source_is_boot_usb(s, h));
    h.usb_source_guard = which != "usb_unguarded";
    if (which == "usb_port_mismatch") ++h.usb_ports[0];
    if (which == "usb_interface_mismatch") ++h.usb_interfaces[0];
    if (which == "usb_geometry_mismatch") h.bytes -= 512;
    if (which == "usb_port_mismatch" || which == "usb_interface_mismatch" || which == "usb_geometry_mismatch")
    {
        assert(!block_source_is_boot_usb(s, h));
        return;
    }
    whole(5, h.bytes);
    assert(block_source_register(5, h) == 0);
    BlockExtent extent;
    assert(block_source_match(s, &extent) == 0);
    assert(block_source_require_usb_guard(s, extent) == (which == "usb_unguarded" ? -EOPNOTSUPP : 0));
    if (which == "usb_duplicate")
    {
        whole(6, h.bytes);
        assert(block_source_register(6, h) == 0);
        assert(block_source_match(s, &extent) == -EEXIST);
    }
    if (which == "usb_disconnect" || which == "usb_replug")
    {
        block_source_disconnect(5, extent.generation);
        if (which == "usb_replug")
        {
            whole(6, h.bytes);
            assert(block_source_register(6, h) == 0);
        }
        assert(block_source_match(s, &extent) == -ESTALE);
    }
}

static void usb_diagnostics_case()
{
    auto s = source(XJ_INSTALLER_SOURCE_USB);
    BlockSourceUsbDiagnostics diagnostics;
    assert(!block_source_usb_diagnostics(s, nullptr));
    assert(block_source_usb_diagnostics(s, &diagnostics));
    assert(!diagnostics.registrations && !diagnostics.controller_matches && !diagnostics.topology_matches);
    assert(diagnostics.expected_port == 2 && diagnostics.expected_interface == 1 && diagnostics.expected_depth == 1);
    auto h = hardware(s);
    whole(5, h.bytes);
    assert(block_source_register(5, h) == 0);
    auto other_controller = controller;
    ++other_controller.slot;
    auto other = h;
    other.controller = &other_controller;
    whole(6, h.bytes);
    assert(block_source_register(6, other) == 0);
    ++h.usb_ports[0];
    whole(7, h.bytes);
    assert(block_source_register(7, h) == 0);
    unsigned before = config_reads;
    assert(block_source_usb_diagnostics(s, &diagnostics));
    assert(config_reads == before && !host_lock_depth);
    assert(diagnostics.registrations == 3 && diagnostics.controller_matches == 2 && diagnostics.topology_matches == 1);
    assert(!diagnostics.disconnected && diagnostics.observed_port == 2 && diagnostics.observed_interface == 1 &&
           diagnostics.observed_depth == 1);
    block_source_disconnect(5, block_access_generation(5));
    assert(block_source_usb_diagnostics(s, &diagnostics) && diagnostics.disconnected == 1);
    s.path[22] += 5;
    assert(block_source_usb_diagnostics(s, &diagnostics));
    assert(diagnostics.expected_port == 7 && diagnostics.controller_matches == 2 && !diagnostics.topology_matches);
    s.status = XJ_INSTALLER_SOURCE_UNSUPPORTED;
    assert(!block_source_usb_diagnostics(s, &diagnostics) && !diagnostics.registrations);
}

int main(int argc, char **argv)
{
    assert(argc == 2); std::string which = argv[1];
    if (which == "usb_diagnostics") { usb_diagnostics_case(); return 0; }
    if (which.rfind("usb", 0) == 0) { usb_case(which); return 0; }
    if (which.rfind("path_", 0) == 0) { path_case(which); return 0; }
    if (which.rfind("handoff_", 0) == 0)
    {
        auto h = handoff();
        if (which == "handoff_bad_version") ++h.version;
        else if (which == "handoff_bad_length") --h.bytes;
        else if (which == "handoff_reserved") h.reserved[1] = 1;
        else if (which == "handoff_unaligned") ++h.root.physical;
        else if (which == "handoff_pagecount") ++h.root.pages;
        else if (which == "handoff_overlap") h.system.physical = h.root.physical + 4096;
        else if (which == "handoff_overflow") h.root.physical = uint64_t(-4096);
        else if (which == "handoff_budget") h.root.bytes = XJ_INSTALLER_PACKAGE_MAX + 1;
        else if (which == "handoff_source_reserved") h.source.reserved[1] = 1;
        else if (which == "handoff_source_reserved0") h.source.reserved0 = 1;
        else if (which == "handoff_source_padding") h.source.path[511] = 1;
        else if (which == "handoff_source_mismatch") ++h.source.sata_port;
        else if (which == "handoff_media_overflow") h.source.volume_offset = uint64_t(-1);
        else if (which == "handoff_loader_overflow") h.loader_image_physical = uint64_t(-1);
        else if (which == "handoff_unsupported")
        { h.source = {}; h.source.status = XJ_INSTALLER_SOURCE_UNSUPPORTED; assert(xj_installer_handoff_valid(&h)); return 0; }
        else assert(false);
        assert(!xj_installer_handoff_valid(&h)); return 0;
    }
    unsigned transport = which == "nvme" || which == "eui_mismatch" ? XJ_INSTALLER_SOURCE_NVME :
                          (which == "ide" ? XJ_INSTALLER_SOURCE_IDE : XJ_INSTALLER_SOURCE_AHCI);
    auto s = source(transport, which == "cd2048" ? XJ_INSTALLER_VOLUME_CD : XJ_INSTALLER_VOLUME_HD,
                    which == "bridge" || which == "bad_bridge");
    auto h = hardware(s);
    if (which == "sata_zero_direct" || which == "sata_zero_pmp_capable")
    {
        s.sata_multiplier = 0;
        s.path[24] = s.path[25] = 0;
        h.sata_direct_zero = which == "sata_zero_direct";
        assert(xj_installer_source_valid(&s));
    }
    whole(5, h.bytes);
    if (which == "none") { BlockExtent out; assert(block_source_match(s, &out) == -ENODEV); return 0; }
    if (which == "bad_register") { h.bytes -= 512; assert(block_source_register(5, h) == -EINVAL); return 0; }
    if (which == "bad_register_sata_zero")
    { h.sata_multiplier = 0; assert(block_source_register(5, h) == -EINVAL); return 0; }
    if (which == "slice_register")
    {
        assert(block_access_register_slice(6, 5, 4096, 4096) == 0);
        assert(block_access_publish_device(6, block_access_generation(6)) == 0);
        h.bytes = 4096; assert(block_source_register(6, h) == -EINVAL); return 0;
    }
    if (which == "ecam_split")
    {
        static MCFG_ENTRY first{}, second{}; first.end_bus = second.end_bus = 255;
        mcfg_entries[0] = &first; mcfg_entries[1] = &second; mcfg_entries_len = 2; controller.op = &pcie_device_op;
        assert(block_source_register(5, h) == -EINVAL); return 0;
    }
    assert(block_source_register(5, h) == 0);
    BlockExtent out;
    if (which == "same_registration") { assert(block_source_register(5, h) == -EEXIST); return 0; }
    if (which == "sata_zero_pmp_capable") { assert(block_source_match(s, &out) == -ENODEV); return 0; }
    if (which == "stale")
    { assert(block_access_unregister(5) == 0); whole(5, h.bytes); assert(block_source_match(s, &out) == -ESTALE); }
    else if (which == "duplicate")
    { whole(6, h.bytes); assert(block_source_register(6, h) == 0); assert(block_source_match(s, &out) == -EEXIST); }
    else if (which == "geometry") { s.physical_block_size = 1024; s.volume_offset *= 2; s.volume_bytes *= 2; assert(block_source_match(s, &out) == -ESTALE); }
    else if (which == "read_only") { s.flags ^= 1; assert(block_source_match(s, &out) == -ESTALE); }
    else if (which == "eui_mismatch") { s.nvme_eui64[0] ^= 1; s.path[26] ^= 1; assert(block_source_match(s, &out) == -ESTALE); }
    else if (which == "bad_bridge") { bridge_buses ^= 0x100; assert(block_source_match(s, &out) == -ESTALE); }
    else
    {
        assert(block_source_match(s, &out) == 0);
        assert(out.device == 5 && out.physical_device == 5 && out.generation == block_access_generation(5));
        if (which == "source_alias")
        {
            assert(block_access_register_slice(6, 5, 4096, 4096) == 0);
            assert(block_access_publish_device(6, block_access_generation(6)) == 0);
            BlockExtent alias; assert(block_access_resolve(6, 0, &alias) == 0);
            assert(alias.physical_device == out.physical_device && alias.physical_generation == out.physical_generation);
            BlockAccessToken lease; assert(block_access_claim(out, false, &lease) == 0);
            BlockAccessToken target; assert(block_access_claim(alias, true, &target) == -EBUSY);
            assert(block_access_release(lease) == 0);
        }
        if (which == "bridge") assert(config_reads == 4);
    }
    assert(!host_lock_depth);
}
