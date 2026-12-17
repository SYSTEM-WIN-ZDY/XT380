# SPDX-License-Identifier: Apache-2.0
"""Run actual mmap/munmap paths with concurrent callers and checked gate ownership."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class EpfMemoryOperationTests(unittest.TestCase):
    def test_selection_publication_and_teardown_share_the_preemptible_gate(self):
        source = (ROOT / 'OpenXJ380/kernel/syscall/sys.cpp').read_text()
        actual = (function(source, 'static uint64_t prot_to_pte_flags(') +
                  function(source, 'sys_(mmap,') + function(source, 'sys_(munmap,'))
        adapter = r'''
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#define SYSCALL_FAULT_(error) uint64_t(-(error))
static constexpr uint64_t PAGE_SIZE = 4096, USER_MMAP_START = 0x400000000000ULL;
static constexpr uint64_t USER_BRK_START = 0x700000000000ULL;
enum { MAP_SHARED=1, MAP_ANONYMOUS=32, MAP_FIXED=16, PROT_NONE=0, PROT_READ=1, PROT_WRITE=2, PROT_EXEC=4 };
enum { VMA_READ=1, VMA_WRITE=2, VMA_EXEC=4, VMA_SHARED=8, VMA_ANON=16, VMA_TYPE_ANON=1, VMA_TYPE_FILE=2 };
static constexpr uint64_t PTE_USER=4, PTE_PRESENT=1, PTE_WRITEABLE=2, PTE_NO_EXECUTE=1ULL<<63;
static constexpr int file_none=1, file_dir=2, file_fbdev=0x20, file_delete=0x4000, file_unlinked=0x8000;
enum { VMA_MEMFILE=0x40, VMA_FILE_SHARED=0x80, VMA_FILE_MAYWRITE=0x100, VMA_RENDER=0x200 };
enum { O_PATH=0x200000, O_ACCMODE=3, O_WRONLY=1, O_RDWR=2 };
struct vma_t { uint64_t vm_start, vm_end, vm_flags, vm_type; int vm_fd; int64_t vm_offset; };
struct vma_manager_t { std::map<uint64_t, vma_t *> areas; };
using page_directory_t = int;
static page_directory_t directory;
struct Process
{
    page_directory_t *pagedir=&directory;
    uint64_t mmap_start=USER_MMAP_START;
    vma_manager_t vma_manager;
};
using pcb_t = Process *;
static Process process;
struct Task { pcb_t parent_group=&process; };
static thread_local Task task;
static std::mutex operation_gate;
static thread_local unsigned gate_depth;
static std::atomic<bool> fail_alloc, fail_lazy, fail_unmap;
static uint64_t last_lazy_flags;
static Task *get_current_task() { return &task; }
static page_directory_t *get_current_directory() { return &directory; }
static void critical() { assert(gate_depth == 1); }
static void mm_op_lock_acquire() { assert(!gate_depth); operation_gate.lock(); gate_depth=1; }
static void mm_op_lock_release() { critical(); gate_depth=0; operation_gate.unlock(); }
static bool align_up_u64(uint64_t value, uint64_t align, uint64_t *out)
{ if(value>UINT64_MAX-align+1) return false; *out=(value+align-1)&~(align-1); return true; }
static bool check_user_overflow(uint64_t address, uint64_t length)
{ return address >= (1ULL<<47) || length > (1ULL<<47)-address; }
static bool user_range_available(pcb_t p, uint64_t address, uint64_t length)
{
    critical();
    for (const auto &entry:p->vma_manager.areas)
        if (entry.second->vm_start < address+length && address < entry.second->vm_end) return false;
    return true;
}
static uint64_t find_user_mmap_range(pcb_t p, uint64_t hint, uint64_t length)
{
    critical();
    std::this_thread::yield(); // A competing caller may run during selection.
    for (uint64_t address=hint; address<USER_BRK_START-length; address+=PAGE_SIZE)
        if (user_range_available(p,address,length)) return address;
    return 0;
}
static vma_t *vma_alloc() { critical(); return fail_alloc.exchange(false) ? nullptr : new vma_t{}; }
static void vma_free(vma_t *vma) { critical(); delete vma; }
static int vma_insert(vma_manager_t *mgr, vma_t *vma)
{
    critical();
    if (!user_range_available(&process,vma->vm_start,vma->vm_end-vma->vm_start)) return -1;
    mgr->areas.emplace(vma->vm_start,vma); return 0;
}
static void vma_remove(vma_manager_t *mgr, vma_t *vma) { critical(); mgr->areas.erase(vma->vm_start); }
static int vma_unmap_range(vma_manager_t *mgr, uint64_t start, uint64_t end)
{
    critical();
    if(fail_unmap.exchange(false)) return -1;
    for (auto it=mgr->areas.begin();it!=mgr->areas.end();)
    {
        vma_t *vma=it->second;
        if(vma->vm_end<=start || vma->vm_start>=end) { ++it; continue; }
        assert(start<=vma->vm_start && vma->vm_end<=end);
        it=mgr->areas.erase(it); delete vma;
    }
    return 0;
}
static bool lazy_infoalloc(pcb_t, uint64_t, uint64_t, uint64_t pte_flags, uint64_t)
{ critical(); last_lazy_flags=pte_flags; return !fail_lazy.exchange(false); }
static void unmap_virtual_page(pcb_t, uint64_t, uint64_t) { critical(); }
static void unmap_page_range(page_directory_t *, uint64_t, uint64_t) { critical(); }
struct FakeNode { int type; };
struct fd_file_handle { FakeNode *node; int flags = 0; };
static bool memfile_is_node(FakeNode *) { return false; }
static bool tmpfs_is_memory_file(FakeNode *) { return false; }
static bool gfx_render_is_file(FakeNode *) { return false; }
static bool vfs_is_readonly(FakeNode *) { return false; }
static bool vma_pin_file(vma_t *, FakeNode *) { critical(); return true; }
static uint64_t linux_data_bytes_in_range(pcb_t, uint64_t, uint64_t) { critical(); return 0; }
static bool linux_data_limit_allows(pcb_t, uint64_t, uint64_t) { critical(); return true; }
struct FdOperation
{
    ~FdOperation() { assert(!gate_depth); }
    int acquire(int fd) { assert(!gate_depth); return fd<0 ? -EBADF : 0; }
    fd_file_handle *get() { static FakeNode node{0}; static fd_file_handle handle{&node}; return &handle; }
};
static uint64_t vfs_map(FakeNode *, uint64_t address, uint64_t, uint64_t, uint64_t, uint64_t)
{ critical(); return address; }
'''
        cases = r'''
int main()
{
    std::set<uint64_t> live;
    std::mutex live_lock;
    std::vector<std::thread> workers;
    for(unsigned i=0;i<8;++i) workers.emplace_back([&] {
        for(unsigned n=0;n<64;++n)
        {
            uint64_t address=sys_mmap(0,PAGE_SIZE,3,MAP_ANONYMOUS,-1,0);
            assert(address>=USER_MMAP_START && address<USER_BRK_START && !gate_depth);
            { std::lock_guard<std::mutex> lock(live_lock); assert(live.insert(address).second); }
            std::this_thread::yield();
            assert(!sys_munmap(address,PAGE_SIZE) && !gate_depth);
            { std::lock_guard<std::mutex> lock(live_lock); assert(live.erase(address)==1); }
        }
    });
    for(auto &thread:workers) thread.join();
    assert(live.empty() && process.vma_manager.areas.empty());

    uint64_t hint=USER_MMAP_START+0x800000;
    uint64_t address=sys_mmap(hint,PAGE_SIZE,3,MAP_ANONYMOUS,-1,0);
    assert(address==hint);
    uint64_t next=sys_mmap(hint,PAGE_SIZE,3,MAP_ANONYMOUS,-1,0);
    assert(next==hint+PAGE_SIZE && !sys_munmap(next,PAGE_SIZE));
    fail_unmap=true;
    assert(int64_t(sys_mmap(hint,PAGE_SIZE,3,MAP_ANONYMOUS|MAP_FIXED,-1,0))==-ENOMEM && !gate_depth);
    assert(process.vma_manager.areas.count(hint)==1);
    fail_unmap=true;
    assert(int64_t(sys_munmap(address,PAGE_SIZE))==-ENOMEM && !gate_depth);
    assert(!process.vma_manager.areas.empty() && !sys_munmap(address,PAGE_SIZE));
    fail_alloc=true;
    assert(int64_t(sys_mmap(0,PAGE_SIZE,3,MAP_ANONYMOUS,-1,0))==-ENOMEM && !gate_depth);
    fail_lazy=true;
    assert(int64_t(sys_mmap(0,PAGE_SIZE,3,MAP_ANONYMOUS,-1,0))==-ENOMEM && !gate_depth);
    assert(process.vma_manager.areas.empty());
    for(unsigned prot : {0u,1u,3u,5u})
    {
        address=sys_mmap(0,PAGE_SIZE,prot,MAP_ANONYMOUS,-1,0);
        if(!prot) assert(!(last_lazy_flags&(PTE_PRESENT|PTE_WRITEABLE)));
        else
        {
            assert(last_lazy_flags&PTE_PRESENT);
            assert(bool(last_lazy_flags&PTE_WRITEABLE)==bool(prot&PROT_WRITE));
            assert(bool(last_lazy_flags&PTE_NO_EXECUTE)==!(prot&PROT_EXEC));
        }
        assert(!sys_munmap(address,PAGE_SIZE));
    }
    assert(int64_t(sys_mmap(0,PAGE_SIZE,3,0,-1,0))==-EBADF && !gate_depth);
    assert(int64_t(sys_mmap(0,0,3,MAP_ANONYMOUS,-1,0))==-EINVAL && !gate_depth);
    assert(int64_t(sys_munmap(1ULL<<47,PAGE_SIZE))==-EFAULT && !gate_depth);
    assert(!sys_munmap(0,0));
    std::puts("Actual mmap/munmap: concurrent selection, publication, teardown and failure scopes passed");
}
'''
        with tempfile.TemporaryDirectory(prefix='epf-memory-') as directory:
            work = Path(directory)
            path = work / 'test.cpp'
            path.write_text(adapter + actual + cases)
            subprocess.run(['c++', '-std=c++17', '-pthread', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-no-pie',
                            str(path), '-o', str(work / 'test')], check=True)
            subprocess.run([str(work / 'test')], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1',
                                'UBSAN_OPTIONS': 'halt_on_error=1'})
