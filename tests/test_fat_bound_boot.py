# SPDX-License-Identifier: Apache-2.0
"""Run the real bound FAT boot validator, including pre-GUI failure diagnostics."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest
from test_block_access import function

ROOT = Path(__file__).resolve().parents[1]


class FatBoundBootTests(unittest.TestCase):
    def test_validation_progress_and_error_preservation(self):
        body = function((ROOT / 'OpenXJ380/driver/fs/fatfs/fatfs.cpp').read_text(),
                        'int fatfs_mount_bound_root(')
        source = r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <efi/root_binding.h>
static void xj_root_binding_put32(uint8_t *p,uint32_t v) { for (unsigned i=0;i<4;++i) p[i]=v>>(8*i); }
static void xj_root_binding_put64(uint8_t *p,uint64_t v) { for (unsigned i=0;i<8;++i) p[i]=v>>(8*i); }
struct Node { uint64_t size; } disk{}, kernel{}, root{};
using vfs_node_t=Node *;
static vfs_node_t rootdir=&root;
static std::vector<uint8_t> bytes(196625, 0x5a);
static int mode, mounts, closes;
struct Event { std::string phase; int error; uint64_t done, total; };
static std::vector<Event> events;
namespace boot_debug {
static void root_status(const char *p,int e,uint64_t d,uint64_t t) { events.push_back({p,e,d,t}); }
}
static vfs_node_t vfs_open(const char *name) {
    return !strcmp(name,"/dev/usb") ? &disk : mode==6 ? nullptr : &kernel;
}
static int vfs_close(vfs_node_t) { ++closes; return mode==5 ? -EIO : 0; }
static int vfs_mount(const char *,vfs_node_t) { ++mounts; return mode==2 ? -EIO : 0; }
static size_t vfs_read(vfs_node_t node,void *output,size_t at,size_t count) {
    if (node==&disk) {
        if (mode==1) return 0;
        memset(output,0,512);auto *p=static_cast<uint8_t *>(output);
        p[510]=0x55;p[511]=0xaa;memcpy(p+82,"FAT32   ",8);p[67]=mode==3 ? 78 : 77;
        return 512;
    }
    if (mode==4 && at==65536) return 0;
    memcpy(output,bytes.data()+at,count);return count;
}
''' + body + r'''
int main() {
    XJ_ROOT_BINDING binding{};
    memcpy(binding.bytes,"XJROOT01",8);xj_root_binding_put32(binding.bytes+8,2);
    xj_root_binding_put32(binding.bytes+12,96);
    binding.bytes[16]=1;binding.bytes[32]=2;binding.bytes[48]=3;binding.bytes[64]=77;
    kernel.size=bytes.size();
    xj_root_binding_put64(binding.bytes+80,kernel.size);
    xj_root_binding_put32(binding.bytes+88,xj_root_binding_crc32c(bytes.data(),bytes.size()));
    xj_root_binding_put32(binding.bytes+92,xj_root_binding_crc32c(binding.bytes,92));
    assert(xj_root_binding_valid(&binding));
    assert(!fatfs_mount_bound_root("/dev/usb",&binding));
    assert(events.back().phase=="FAT root ready" && events.back().done==bytes.size() && closes==2);
    const char *phases[]={"", "FAT read boot sector", "FAT mount filesystem", "FAT volume identity",
                          "FAT verify kernel", "FAT kernel checksum", "FAT open kernel"};
    for (mode=1;mode<=6;++mode) {
        events.clear();mounts=closes=0;
        if (mode==5) bytes[100]^=1;
        const int result=fatfs_mount_bound_root("/dev/usb",&binding);
        assert(result==(mode==3 || mode==5 || mode==6 ? -EUCLEAN : -EIO));
        assert(events.back().phase==phases[mode] && events.back().error==result);
        if (mode==1 || mode==3) assert(!mounts);
        if (mode==4) assert(events.back().done==65536);
        if (mode==5) bytes[100]^=1;
    }
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-fat-boot-') as folder:
            work = Path(folder)
            (work / 'efi').mkdir()
            shutil.copyfile(ROOT / 'OpenXJ380/include/efi/root_binding.h', work / 'efi/root_binding.h')
            (work / 'main.cpp').write_text(source)
            subprocess.run(['clang++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                            '-I', str(work), str(work / 'main.cpp'), '-o', str(work / 'main')],
                           check=True, timeout=60)
            subprocess.run([str(work / 'main')], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
