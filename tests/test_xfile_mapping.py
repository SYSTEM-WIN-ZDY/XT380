# SPDX-License-Identifier: Apache-2.0
"""Deterministic native allocator race plus real XFILE open/close rollback."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class XfileMappingTests(unittest.TestCase):
    def test_selection_publication_and_xfile_lifetime(self):
        page=(ROOT/'OpenXJ380/kernel/memory/page.cpp').read_text()
        file=(ROOT/'OpenXJ380/kernel/syscall/xapi/xfile.cpp').read_text()
        allocator=function(page,'uint64_t page_alloc_random(')
        old=allocator.replace('page_alloc_random(', 'unlocked_page_alloc_random(',1).replace(
            '    MmOperationScope operation((flags & PTE_USER) != 0);\n','')
        actual='\n'.join((function(page,'static uint64_t find_free_user_range('),allocator,old,
                          function(page,'uint64_t page_reserve_process_user_range(')))
        actual+='\n'+'\n'.join(function(file,marker) for marker in (
            'static void xfile_unmap_user_range(', 'static ssize_t xfile_write_from_user(',
            'static ssize_t xfile_read_to_user(', 'static char *xfile_build_user_path(',
            'uint64_t do_xapi_OpenFile(', 'void do_xapi_CloseFile('))
        scope=(ROOT/'OpenXJ380/include/mm/lazyalloc.h').read_text().split('class MmOperationScope',1)[1]
        with tempfile.TemporaryDirectory(prefix='xj380-xfile-map-') as temporary:
            work=Path(temporary)
            (work/'actual.inc').write_text(actual)
            source=r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
using std::size_t;
static constexpr uint64_t PAGE_SIZE=4096, PAGE_MASK=~(PAGE_SIZE-1);
static constexpr uint64_t USER_MMAP_START=0x400000000000ULL, USER_BRK_START=0x700000000000ULL;
static constexpr uint64_t PTE_PRESENT=1,PTE_WRITEABLE=2,PTE_USER=4,PTE_FRAME_ALLOCATED=512,PTE_NO_EXECUTE=1ULL<<63;
static constexpr size_t XAPI_IO_BOUNCE_BYTES=65536, XAPI_USER_PATH_MAX=4096;
#define MIN(a,b) std::min<size_t>(a,b)
struct Range { uint64_t start,end; };
struct Vmas { std::vector<Range> ranges; };
struct mm_virtual_page_t { uint64_t start,count; };
struct Node { void *data; Node *next; };
struct Queue { int lock; Node *head=nullptr; };
struct Directory {};
using page_directory_t=Directory;
struct Process { Directory *pagedir; uint64_t mmap_start=USER_MMAP_START; Vmas vma_manager; Queue *virt_queue; };
using pcb_t=Process *;
static Directory directory;
static Queue reservations;
static Process process{&directory,USER_MMAP_START,{},&reservations};
#define queue_foreach(q,n) for(Node *n=(q)->head;n;n=n->next)
static std::recursive_mutex operation_gate;
static std::mutex state_lock,file_lock;
static thread_local unsigned gate_depth=0,slot=0;
static std::atomic<bool> pause_once{false},paused{false},resume_owner{false},b_attempted{false},b_done{false};
static std::atomic<int> fail_after{-1};
static uint64_t next_frame=PAGE_SIZE;
static unsigned collisions=0;
static std::map<uint64_t,uint64_t> mappings;
static std::map<uint64_t,std::array<unsigned char,PAGE_SIZE>> frames;
static void mm_op_lock_acquire() { if(slot==2)b_attempted=true; operation_gate.lock(); ++gate_depth; }
static void mm_op_lock_release() { assert(gate_depth); --gate_depth; operation_gate.unlock(); }
SCOPE
static uint64_t page_align_up(uint64_t n) { return (n+PAGE_SIZE-1)&PAGE_MASK; }
static void spin_lock(int *) { assert(gate_depth || slot==1 || slot==2); }
static void spin_unlock(int *) { assert(gate_depth || slot==1 || slot==2); }
static Range *vma_find_intersection(Vmas *v,uint64_t a,uint64_t b) {
    assert(gate_depth || slot==1 || slot==2);
    for(auto &r:v->ranges)if(a<r.end&&b>r.start)return &r;
    return nullptr;
}
static uint64_t translate_address(Directory *,uint64_t address) {
    uint64_t result=0;
    { std::lock_guard<std::mutex> lock(state_lock); auto it=mappings.find(address&PAGE_MASK);
      if(it!=mappings.end())result=it->second+(address&(PAGE_SIZE-1)); }
    if(!result&&slot==1&&pause_once.exchange(false)) {
        paused=true; while(!resume_owner)std::this_thread::yield();
    }
    return result;
}
static uint64_t alloc_frames(size_t n) {
    int remaining=fail_after.load();
    if(remaining==0)return 0;
    if(remaining>0)--fail_after;
    std::lock_guard<std::mutex> lock(state_lock);
    uint64_t first=next_frame; next_frame+=n*PAGE_SIZE;
    for(size_t i=0;i<n;++i)frames[first+i*PAGE_SIZE]={};
    return first;
}
static void free_frames(uint64_t start,size_t n) {
    std::lock_guard<std::mutex> lock(state_lock);
    for(size_t i=0;i<n;++i)assert(frames.erase(start+i*PAGE_SIZE)==1);
}
static pcb_t find_process_by_pagedir(Directory *) { return &process; }
static void page_map_to(Directory *,uint64_t address,uint64_t frame,uint64_t) {
    std::lock_guard<std::mutex> lock(state_lock);
    if(mappings.count(address))++collisions;
    mappings[address]=frame;
}
static void unmap_page_range(Directory *,uint64_t address,uint64_t length) {
    assert(gate_depth);
    std::lock_guard<std::mutex> lock(state_lock);
    for(uint64_t a=address;a<address+length;a+=PAGE_SIZE) {
        auto it=mappings.find(a&PAGE_MASK); if(it==mappings.end())continue;
        assert(frames.erase(it->second)==1); mappings.erase(it);
    }
}
static bool lazy_infoalloc(pcb_t p,uint64_t a,uint64_t length,uint64_t,uint64_t) {
    MmOperationScope operation;
    auto *range=new mm_virtual_page_t{a,length/PAGE_SIZE};
    p->virt_queue->head=new Node{range,p->virt_queue->head}; return true;
}
struct XFILE { uint64_t length; void *buffer; char path[256]; };
struct File { uint64_t size=10; std::string data="void-live\n"; unsigned refs=0; };
using vfs_node_t=File *;
static File fixture;
constexpr int IME_FILE_READ=1,VFS_STATUS_FAILED=-1;
static page_directory_t *xapi_current_pagedir() { return &directory; }
static int xapi_copy_string_from_user(char **out,const char *s,size_t) { *out=strdup(s); return *out?0:-ENOMEM; }
static char *vfs_cwd_path_build(char *s) { return strdup(s); }
static vfs_node_t vfs_open(const char *) { std::lock_guard<std::mutex> lock(file_lock); ++fixture.refs; return &fixture; }
static void vfs_close(vfs_node_t f) { std::lock_guard<std::mutex> lock(file_lock); assert(f->refs); --f->refs; }
static bool vfs_check_access(vfs_node_t,const char *,int) { return true; }
static int vfs_last_error() { return EIO; }
static void vfs_update(vfs_node_t) {}
static size_t vfs_read(vfs_node_t f,void *out,size_t offset,size_t length) {
    std::lock_guard<std::mutex> lock(file_lock); size_t n=std::min(length,f->data.size()-std::min(offset,f->data.size()));
    memcpy(out,f->data.data()+std::min(offset,f->data.size()),n); return n;
}
static size_t vfs_write(vfs_node_t f,void *data,size_t offset,size_t n) {
    std::lock_guard<std::mutex> lock(file_lock); f->data.replace(offset,n,(char *)data,n); return n;
}
static bool user_copy(void *user,void *host,size_t bytes,bool to_user) {
    std::lock_guard<std::mutex> lock(state_lock);
    uint64_t address=(uint64_t)user;
    for(size_t i=0;i<bytes;++i) {
        auto it=mappings.find((address+i)&PAGE_MASK); if(it==mappings.end())return false;
        auto &value=frames.at(it->second)[(address+i)&(PAGE_SIZE-1)];
        if(to_user)value=((unsigned char *)host)[i]; else ((unsigned char *)host)[i]=value;
    } return true;
}
static bool copy_to_user_pagedir(Directory *,void *dst,const void *src,size_t n) { return user_copy(dst,(void *)src,n,true); }
static bool copy_from_user_pagedir(Directory *,void *dst,const void *src,size_t n) { return user_copy((void *)src,dst,n,false); }
static bool user_range_mapped(Directory *,const void *p,size_t n) {
    std::lock_guard<std::mutex> lock(state_lock);
    for(uint64_t a=(uint64_t)p&PAGE_MASK;a<(uint64_t)p+n;a+=PAGE_SIZE)if(!mappings.count(a))return false;
    return true;
}
static bool xapi_checked_add_size(size_t a,size_t b,size_t *out) { if(a>SIZE_MAX-b)return false; *out=a+b; return true; }
#include "actual.inc"
static void reset() {
    assert(!gate_depth); mappings.clear();frames.clear(); process.mmap_start=USER_MMAP_START;
    while(reservations.head) { auto *n=reservations.head; reservations.head=n->next; delete (mm_virtual_page_t *)n->data; delete n; }
    collisions=0; fail_after=-1; pause_once=false; paused=false; resume_owner=false; b_attempted=false;b_done=false;
}
static void wait_for(const std::atomic<bool> &flag) {
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while(!flag) { assert(std::chrono::steady_clock::now()<deadline);std::this_thread::yield(); }
}
static void selection_race(bool fixed) {
    reset(); pause_once=true; uint64_t a=0,b=0;
    auto allocate=fixed?page_alloc_random:unlocked_page_alloc_random;
    std::thread first([&]{slot=1;a=allocate(&directory,PAGE_SIZE,PTE_PRESENT|PTE_USER);});
    wait_for(paused);
    std::thread second([&]{slot=2;b=allocate(&directory,PAGE_SIZE,PTE_PRESENT|PTE_USER);b_done=true;});
    if(fixed) {wait_for(b_attempted);assert(!b_done);} else wait_for(b_done);
    resume_owner=true;first.join();second.join();
    assert(a&&b); if(fixed)assert(a!=b&&!collisions); else assert(a==b&&collisions==1);
}
static void xfile_lifetime() {
    reset(); const char *path="/etc/hostname"; uint64_t a=0,b=0;
    std::thread first([&]{slot=1;a=do_xapi_OpenFile((uint64_t)path);});
    std::thread second([&]{slot=2;b=do_xapi_OpenFile((uint64_t)path);});
    first.join();second.join(); assert(a&&b&&a!=b&&!collisions);
    XFILE fa{},fb{};assert(copy_from_user_pagedir(&directory,&fa,(void *)a,sizeof(fa)));
    assert(copy_from_user_pagedir(&directory,&fb,(void *)b,sizeof(fb)));
    assert(fa.buffer!=fb.buffer&&fa.length==10&&fb.length==10);
    do_xapi_CloseFile(a); char data[10];
    assert(copy_from_user_pagedir(&directory,data,fb.buffer,10)&&!memcmp(data,"void-live\n",10));
    do_xapi_CloseFile(b); assert(mappings.empty()&&frames.empty()&&!fixture.refs&&!gate_depth);
    uint64_t reserved=page_reserve_process_user_range(&process,2*PAGE_SIZE);
    uint64_t native=do_xapi_OpenFile((uint64_t)path);assert(native>=reserved+2*PAGE_SIZE);
    do_xapi_CloseFile(native);assert(mappings.empty()&&frames.empty());
    for(int failure:{0,1}) {reset();fail_after=failure; assert(!do_xapi_OpenFile((uint64_t)path));
        assert(mappings.empty()&&frames.empty()&&!fixture.refs&&!gate_depth);}
}
int main() {
    selection_race(false);selection_race(true);xfile_lifetime();reset();
    puts("Production XFILE: old race reproduced; publication, close isolation, reservations and OOM passed");
}
'''.replace('SCOPE','class MmOperationScope'+scope)
            (work/'test.cpp').write_text(source)
            binary=work/'test'
            subprocess.run(['clang++','-std=c++17','-pthread','-Wall','-Wextra','-Werror','-g','-O1',
                            '-fsanitize=address,undefined','-fno-omit-frame-pointer','-I',str(work),
                            str(work/'test.cpp'),'-o',str(binary)],check=True)
            subprocess.run([str(binary)],check=True,timeout=30,
                           env={**os.environ,'ASAN_OPTIONS':'abort_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
