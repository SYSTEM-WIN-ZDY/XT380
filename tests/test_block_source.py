#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Actual firmware-path parser and source sidecar against the actual registry."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest
from test_block_access import function, host_core

ROOT = Path(__file__).resolve().parents[1]
SCENARIOS = (
    'usb', 'usb_hub', 'usb_lun0', 'usb_bad_lun', 'usb_deep', 'usb_bad_order', 'usb_readonly',
    'usb_port_mismatch', 'usb_interface_mismatch', 'usb_geometry_mismatch', 'usb_unguarded',
    'usb_duplicate', 'usb_disconnect', 'usb_replug', 'usb_diagnostics',
    'ahci', 'nvme', 'ide', 'cd2048', 'bridge', 'none', 'bad_register', 'slice_register',
    'sata_zero_direct', 'sata_zero_pmp_capable', 'bad_register_sata_zero', 'path_sata_zero',
    'ecam_split', 'same_registration', 'stale', 'duplicate', 'geometry', 'read_only',
    'eui_mismatch', 'bad_bridge', 'source_alias',
    'path_truncated', 'path_length_zero', 'path_length_overflow', 'path_multi_instance',
    'path_usb', 'path_raid_vendor', 'path_network', 'path_pmp', 'path_lun', 'path_bad_function',
    'path_bad_device', 'path_root_uid_is_not_segment', 'path_bad_root', 'path_zero_partition',
    'path_zero_media_blocks', 'path_nested_media', 'path_too_many_pci', 'path_nvme_nsid_zero',
    'path_atapi_unit', 'handoff_bad_version', 'handoff_bad_length', 'handoff_reserved',
    'handoff_unaligned', 'handoff_pagecount', 'handoff_overlap', 'handoff_overflow',
    'handoff_budget', 'handoff_source_reserved', 'handoff_source_reserved0', 'handoff_source_padding', 'handoff_source_mismatch',
    'handoff_media_overflow', 'handoff_loader_overflow', 'handoff_unsupported',
)


class BlockSourceTest(unittest.TestCase):
    def test_actual_parser_sidecar_and_registry(self):
        with tempfile.TemporaryDirectory(prefix='xj380-block-source-') as temporary:
            work = Path(temporary)
            (work / 'efi').mkdir()
            (work / 'pci').mkdir()
            for header in ('block_access.h', 'block_source.h', 'efi/installer_handoff.h'):
                shutil.copyfile(ROOT / 'OpenXJ380/include' / header, work / header)
            (work / 'pci/pci.h').write_text('''#pragma once
#include <stdint.h>
#define PCI_MCFG_MAX_ENTRIES_LEN 1024
struct pci_device_op_t {
    uint32_t (*read)(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
    void (*write)(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
};
struct pci_device_t {
    uint32_t class_code; uint16_t segment; uint8_t bus, slot, func;
    pci_device_op_t *op;
};
''')
            (work / 'pci/mcfg.h').write_text('''#pragma once
#include <stdint.h>
struct MCFG_ENTRY {
    uint64_t base_address; uint16_t pci_segment_group;
    uint8_t start_bus, end_bus; uint32_t reserved;
};
''')
            source = (ROOT / 'OpenXJ380/driver/block_source.cpp').read_text()
            source = source.replace(function(source, 'static uint64_t source_irq_save('),
                                    'static uint64_t source_irq_save() { ++host_lock_depth; return 0; }')
            source = source.replace(function(source, 'static void source_irq_restore('),
                                    'static void source_irq_restore(uint64_t) { --host_lock_depth; }')
            (work / 'block_source_host.inc').write_text(source)
            (work / 'block_access_host.inc').write_text(host_core(
                (ROOT / 'OpenXJ380/driver/block_access.cpp').read_text()))
            binary = work / 'harness'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-g', '-O1', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                            '-I', str(work), str(ROOT / 'tests/block_source_harness.cpp'), '-o', str(binary)], check=True)
            for scenario in SCENARIOS:
                with self.subTest(scenario=scenario):
                    subprocess.run([str(binary), scenario], check=True,
                                   env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})


if __name__ == '__main__':
    unittest.main()
