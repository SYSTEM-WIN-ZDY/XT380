#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Actual ATAPI capacity decoder/request construction and AHCI last-block I/O."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from test_ahci_flush import function

ROOT = Path(__file__).resolve().parents[1]


class AhciCapacityTest(unittest.TestCase):
    def test_actual_capacity_and_last_block(self):
        with tempfile.TemporaryDirectory(prefix='xj380-ahci-capacity-') as temporary:
            work = Path(temporary)
            (work / 'ahci').mkdir()
            (work / 'ahci/ahci.h').write_text('#include "' + str(ROOT / 'OpenXJ380/include/ahci/ahci.h') + '"\n')
            (work / 'krlibc.h').write_text('''#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#define PAGE_SIZE 4096
void write_serial_fmt(const char *, ...);
''')
            (work / 'vbuffer.h').write_text('''#pragma once
struct list_head { list_head *next, *prev; };
struct vecbuf { struct { void *buffer; unsigned long size; } buf; list_head components; };
''')
            atapi = (ROOT / 'OpenXJ380/driver/ahci/atapi.cpp').read_bytes().decode('utf-8', errors='surrogateescape')
            ahci = (ROOT / 'OpenXJ380/driver/ahci/ahci.cpp').read_text()
            helpers = '\n'.join(function(atapi, marker) for marker in
                                ('void scsi_parse_capacity(', 'void scsi_create_packet12(', 'void scsi_create_packet16('))
            helpers += '\n' + function(ahci, 'size_t ahci_read(')
            helpers += '\n' + function(ahci, 'void sata_create_fis(')
            (work / 'ahci_capacity_production.inc').write_text(helpers)
            begin = ahci.index('        memset(cmd_table, 0, sizeof(struct hba_cmdt));',
                               ahci.index('// 准备READ CAPACITY命令'))
            end = ahci.index('        // 重新绑定', begin)
            (work / 'ahci_capacity_request_production.inc').write_text(ahci[begin:end])
            begin = atapi.index('    sata_create_fis(fis, ATA_PACKET, (size << 8), 0);')
            end = atapi.index('\n\n', begin)
            (work / 'atapi_runtime_fis_production.inc').write_text(atapi[begin:end])
            binary = work / 'harness'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-g', '-O1', '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I', str(work),
                            str(ROOT / 'tests/ahci_capacity_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0', 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
