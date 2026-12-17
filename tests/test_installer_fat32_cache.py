# SPDX-License-Identifier: Apache-2.0
"""Actual private FAT window I/O: authority, coherence and fresh readback."""
from pathlib import Path
import os,shutil,subprocess,tempfile,unittest
from test_block_access import function
ROOT=Path(__file__).resolve().parents[1]
class InstallerFat32CacheTests(unittest.TestCase):
    def test_actual_private_io_cache_is_bounded_coherent_and_fail_closed(self):
        if not shutil.which('clang++'): self.skipTest('clang++ required')
        body=function((ROOT/'OpenXJ380/driver/fs/fatfs/fatfs.cpp').read_text(),'static int esp_io(')
        with tempfile.TemporaryDirectory(prefix='xj380-fat32-cache-') as temporary:
            work=Path(temporary);source=work/'cache.cpp';binary=work/'cache'
            source.write_text(r'''
#include <installer/progress.h>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>
struct Window { void *node; uint64_t offset, bytes; };
struct Status { bool io_started=false, io_failed=false; };
struct EspContext {
    Window window; Status status; const void *root_plan=nullptr;
    xjinstaller::ProgressObserver observer; bool formatting=false;
    uint64_t format_done=0,format_total=0; int error=0;
    uint64_t root_cache_tags[2048]{}; uint8_t root_cache[2048][512]{};
};
static EspContext *esp_contexts[1];
static std::vector<uint8_t> disk(8<<20);
static unsigned reads=0,writes=0,validations=0; static bool owner=true,short_read=false,short_write=false;
static bool fatfs_esp_private_drive(unsigned d) { return !d && esp_contexts[0]; }
static int esp_stop(EspContext *c,int e,bool failed=false) { if(!c->error)c->error=e;c->status.io_failed|=failed;return c->error; }
static int esp_validate(EspContext *c) { ++validations;return c->error?c->error:owner?0:esp_stop(c,-EPERM); }
static size_t vfs_read(void *,void *p,uint64_t at,size_t n) {
    ++reads;assert(at+n<=disk.size());memcpy(p,disk.data()+at,n);return n-(short_read?1:0);
}
static size_t vfs_write(void *,const void *p,uint64_t at,size_t n) {
    ++writes;assert(at+n<=disk.size());memcpy(disk.data()+at,p,n);return n-(short_write?1:0);
}
''' + body + r'''
int main() {
    for(size_t i=0;i<disk.size();++i)disk[i]=uint8_t(i*17+(i/512));
    auto c=std::make_unique<EspContext>();c->window={&disk,4096,4<<20};c->root_plan=c.get();esp_contexts[0]=c.get();
    uint8_t a[1024],b[1024];
    assert(!esp_io(0,a,2,2,false)&&reads==1);
    assert(!esp_io(0,b,2,2,false)&&reads==1&&!memcmp(a,b,sizeof(a))&&validations==2);
    memset(b,0x73,sizeof(b));assert(!esp_io(0,b,2,2,true)&&writes==1);
    assert(!memcmp(disk.data()+4096+1024,b,sizeof(b)));
    assert(!esp_io(0,a,2,2,false)&&reads==1&&!memcmp(a,b,sizeof(a)));
    assert(!esp_io(0,a,2050,2,false)&&reads==2); // Direct-map alias evicts, never returns a different sector.
    assert(!esp_io(0,a,2,2,false)&&reads==3&&!memcmp(a,b,sizeof(a)));
    assert(!esp_io(0,a,3,2,false)&&reads==4); // Partial hit still uses one complete real request.
    assert(!esp_io(0,a,3,2,false)&&reads==4);
    unsigned before=reads;assert(esp_io(0,a,8191,2,false)==-EINVAL&&reads==before);
    c->error=0;owner=false;assert(esp_io(0,a,3,2,false)==-EPERM&&reads==before);owner=true;c->error=0;
    assert(!esp_io(0,a,0,1,false));before=reads;
    c->formatting=true;memset(b,0x42,512);assert(!esp_io(0,b,0,1,true));c->formatting=false;
    assert(!esp_io(0,a,0,1,false)&&!memcmp(a,b,512)&&reads==before); // Formatting cannot leave a stale cached BPB.
    auto verifier=std::make_unique<EspContext>();verifier->window=c->window;verifier->root_plan=verifier.get();
    disk[4096]=0x9d;esp_contexts[0]=verifier.get();
    assert(!esp_io(0,a,0,1,false)&&a[0]==0x9d&&reads==before+1); // Independent post-close context has no writer bytes.
    before=reads;short_read=true;assert(esp_io(0,a,10,1,false)==-EIO&&verifier->status.io_failed);
    assert(esp_io(0,a,0,1,false)==-EIO&&reads==before+1);short_read=false;
    esp_contexts[0]=c.get();short_write=true;before=writes;
    assert(esp_io(0,b,2,1,true)==-EIO&&c->status.io_failed&&writes==before+1);
    before=reads;assert(esp_io(0,a,2,1,false)==-EIO&&reads==before);short_write=false;
    auto ordinary=std::make_unique<EspContext>();ordinary->window=c->window;esp_contexts[0]=ordinary.get();
    before=reads;assert(!esp_io(0,a,0,1,false)&&!esp_io(0,a,0,1,false)&&reads==before+2); // Ordinary ESP path unchanged.
    ordinary->root_plan=ordinary.get();std::vector<uint8_t> large(2049*512);
    assert(!esp_io(0,large.data(),100,2049,false));
    assert(!memcmp(large.data(),disk.data()+4096+100*512,large.size()));
}
''')
            subprocess.run(['clang++','-std=c++17','-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-idirafter',str(ROOT/'include'),str(source),'-o',str(binary)],check=True)
            subprocess.run([str(binary)],check=True,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=0'})
if __name__=='__main__':unittest.main()
