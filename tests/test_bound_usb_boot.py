# SPDX-License-Identifier: Apache-2.0
"""Bootstrap disk readiness is read-only and is never a root authorization."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

from test_block_access import function

ROOT = Path(__file__).resolve().parents[1]


class BoundUsbBootTests(unittest.TestCase):
    def test_actual_readiness_with_whole_devices_and_bad_reads(self):
        implementation = (ROOT / 'OpenXJ380/driver/fs/partition.cpp').read_text()
        types = (ROOT / 'OpenXJ380/include/fs/partition.h').read_text()
        types = '\n'.join(line for line in types.splitlines() if not line.startswith('#include'))
        source = r'''
#include <cassert>
#include <cctype>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <efi/root_binding.h>
#include "partition_types.inc"
struct device_t { unsigned flag=0, type=1; size_t sector_size=512, size=1024*1024;
                  char drive_name[64]="usb0"; };
static constexpr unsigned DEVICE_BLOCK=1;
static device_t devices[256];
static uint8_t headers[256][4096];
static unsigned reads;
static int fail_device=-1;
static device_t *get_device(unsigned id) { return &devices[id]; }
static size_t device_read(size_t lba,size_t count,void *out,unsigned id) {
    assert(lba==1 && count==1 && devices[id].flag && devices[id].type==DEVICE_BLOCK);
    assert(devices[id].sector_size>=512 && devices[id].sector_size<=4096);
    ++reads;
    if (int(id)==fail_device) return 0;
    memcpy(out,headers[id],devices[id].sector_size);return 1;
}
''' + function(implementation, 'static bool partition_name_is_slice(') + '\n' + function(
            implementation, 'bool partition_boot_disk_present(') + r'''
int main() {
    XJ_ROOT_BINDING binding{};
    memcpy(binding.bytes,"XJROOT01",8);
    binding.bytes[8]=2; binding.bytes[12]=96; binding.bytes[16]=1; binding.bytes[32]=2;
    binding.bytes[48]=3; binding.bytes[64]=77; binding.bytes[80]=1;
    const uint32_t crc=xj_root_binding_crc32c(binding.bytes,92);
    for(unsigned i=0;i<4;++i) binding.bytes[92+i]=crc>>(8*i);
    assert(xj_root_binding_valid(&binding));
    assert(!partition_boot_disk_present(nullptr) && !reads);
    assert(!partition_boot_disk_present(&binding) && !reads);
    devices[0].flag=1;
    assert(!partition_boot_disk_present(&binding) && reads==1); // No GPT signature.
    memcpy(headers[0],GPT_HEADER_SIGNATURE,8);
    assert(!partition_boot_disk_present(&binding)); // Another disk's GUID.
    memcpy(headers[0]+offsetof(GPT_DPT,disk_guid),binding.bytes+16,16);
    assert(partition_boot_disk_present(&binding));
    fail_device=0;
    assert(!partition_boot_disk_present(&binding));
    fail_device=-1;
    devices[0].flag=0;
    devices[23]=device_t{}; devices[23].flag=1; devices[23].sector_size=4096;
    strcpy(devices[23].drive_name,"nvme0"); memcpy(headers[23],headers[0],4096);
    assert(partition_boot_disk_present(&binding)); // Internal roots avoid a pointless USB wait.
    for (unsigned bad=0;bad!=6;++bad) {
        devices[23]=device_t{}; devices[23].flag=1;
        if(bad==0) strcpy(devices[23].drive_name,"usb0p1");
        if(bad==1) devices[23].sector_size=8192;
        if(bad==2) devices[23].sector_size=256;
        if(bad==3) devices[23].sector_size=768;
        if(bad==4) devices[23].type=2;
        if(bad==5) devices[23].size=512;
        reads=0; assert(!partition_boot_disk_present(&binding) && !reads);
    }
    binding.bytes[92]^=1;
    reads=0; assert(!partition_boot_disk_present(&binding) && !reads);
    // A readiness hint does not parse/authorize GPT. The separate production
    // selector test rejects bad CRCs, duplicate identities and missing slices.
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-bound-usb-') as folder:
            work = Path(folder)
            (work / 'efi').mkdir()
            shutil.copyfile(ROOT / 'OpenXJ380/include/efi/root_binding.h', work / 'efi/root_binding.h')
            (work / 'partition_types.inc').write_text(types)
            (work / 'main.cpp').write_text(source)
            subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I', str(work),
                            str(work / 'main.cpp'), '-o', str(work / 'main')], check=True, timeout=60)
            subprocess.run([str(work / 'main')], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
