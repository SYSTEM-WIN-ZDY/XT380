# SPDX-License-Identifier: Apache-2.0
"""Production lazy allocation: concurrent reservation ownership and zero-before-PTE publication."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class EpfLazyFaultTests(unittest.TestCase):
    def test_concurrent_faults_and_mapping_metadata_have_one_preemptible_owner(self):
        source = (ROOT / 'OpenXJ380/kernel/memory/lazyalloc.cpp').read_text()
        scope = re.search(r'struct LazyMemoryOperation\s*\{.*?\n\};', source, re.S).group()
        actual = scope + '\n' + '\n'.join(function(source, name) for name in (
            'static bool lazy_range_end(', 'errno_t lazy_tryalloc(', 'void unmap_virtual_page(',
            'bool lazy_infoalloc(', 'void lazy_free('))
        adapter = r'''
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
using errno_t=int;
static constexpr int EOK=0;
static constexpr uint64_t PAGE_SIZE=4096, PAGE_MASK=~4095ULL, MAP_FIXED=16, PTE_PRESENT=1;
static constexpr uint64_t PTE_FRAME_ALLOCATED=1ULL<<62;
#define MIN(a,b) ((a)<(b)?(a):(b))
#define MAX(a,b) ((a)>(b)?(a):(b))
static std::recursive_mutex operation_gate;
static thread_local unsigned gate_depth, spin_depth, preemption_depth;
static unsigned scheduler_disable_depth() { return preemption_depth; }
static void mm_op_lock_acquire() { assert(!spin_depth && !preemption_depth); operation_gate.lock(); ++gate_depth; }
static void mm_op_lock_release() { assert(gate_depth && !spin_depth); --gate_depth; operation_gate.unlock(); }
static void slow() { assert(gate_depth && !spin_depth && !preemption_depth); }
struct Spin { std::mutex value; };
static void spin_lock(Spin *lock) { lock->value.lock(); ++spin_depth; }
static void spin_unlock(Spin *lock) { assert(spin_depth); --spin_depth; lock->value.unlock(); }
struct Node { size_t index; void *data; Node *next; };
struct Queue { Spin lock; Node *head=nullptr; size_t size=0, next=0; };
#define queue_foreach(queue,node) for(Node *node=(queue)->head;node;node=node->next)
struct mm_virtual_page_t { uint64_t start,count,flags,pte_flags; size_t index; };
struct Directory { std::map<uint64_t,uint64_t> pages; };
struct Process { Queue *virt_queue; Directory *pagedir; };
using pcb_t=Process *;
static Directory directory;
static Queue queue;
static Process process{&queue,&directory};
static std::map<uint64_t,std::array<unsigned char,PAGE_SIZE>> frames;
static uint64_t next_frame=PAGE_SIZE;
static int fail_heap=-1, fail_frame=-1, fail_queue=-1, fail_table=-1;
static int allocations;
static bool fail(int &counter) { if(counter<0) return false; if(!counter--) { counter=-1; return true; } return false; }
static void *tracked_alloc(size_t size)
{
    slow();
    if(fail(fail_heap)) return nullptr;
    ++allocations;
    return std::malloc(size);
}
static void tracked_free(void *value) { slow(); if(value) { --allocations; std::free(value); } }
static size_t queue_enqueue(Queue *q,void *data)
{
    slow(); if(fail(fail_queue)) return size_t(-1);
    Node *node=new Node{++q->next,data,nullptr};
    spin_lock(&q->lock); node->next=q->head; q->head=node; ++q->size; spin_unlock(&q->lock);
    return node->index;
}
static void *queue_remove_at(Queue *q,size_t index)
{
    slow(); Node *removed=nullptr;
    spin_lock(&q->lock);
    for(Node **link=&q->head;*link;link=&(*link)->next)
        if((*link)->index==index) { removed=*link; *link=removed->next; --q->size; break; }
    spin_unlock(&q->lock);
    if(!removed) return nullptr;
    void *data=removed->data; delete removed; return data;
}
static uint64_t alloc_frames(unsigned count)
{
    slow(); assert(count==1); if(fail(fail_frame)) return 0;
    uint64_t frame=next_frame; next_frame+=PAGE_SIZE; frames[frame].fill(0xa5); return frame;
}
static void *phys_to_virt(uint64_t frame) { slow(); return frames.at(frame).data(); }
static uint64_t translate_address(Directory *dir,uint64_t address)
{
    slow(); auto it=dir->pages.find(address&PAGE_MASK);
    return it==dir->pages.end()?0:it->second+(address&4095);
}
static void free_frames(uint64_t frame,unsigned count)
{
    slow(); assert(count==1 && frames.erase(frame)==1);
}
static bool page_map_new_user_page(Directory *dir,uint64_t address,uint64_t frame,uint64_t flags)
{
    slow(); assert(!dir->pages.count(address) && (flags&PTE_FRAME_ALLOCATED));
    for(unsigned char byte:frames.at(frame)) assert(!byte); // No present PTE exposes dirty frame bytes.
    if(fail(fail_table)) return false;
    dir->pages[address]=frame;
    return true;
}
static void unmap_page(Directory *dir,uint64_t address)
{
    slow(); auto it=dir->pages.find(address);
    if(it!=dir->pages.end()) { frames.erase(it->second); dir->pages.erase(it); }
}
static Directory *get_current_directory() { return &directory; }
static void unmap_page_range(Directory *dir,uint64_t start,uint64_t length)
{ for(uint64_t address=start;address<start+length;address+=PAGE_SIZE) unmap_page(dir,address); }
static void page_map_range_to_random(Directory *,uint64_t,uint64_t,uint64_t) { slow(); }
#define malloc tracked_alloc
#define free tracked_free
'''
        cases = r'''
static void clear(uint64_t start,uint64_t length)
{
    mm_op_lock_acquire();
    unmap_virtual_page(&process,start,length);
    unmap_page_range(&directory,start,length);
    mm_op_lock_release();
}
int main()
{
    constexpr uint64_t base=0x40000000;
    assert(lazy_infoalloc(&process,base,16*PAGE_SIZE,7,0x22));
    std::atomic<unsigned> entered{0};
    std::vector<std::thread> workers;
    for(unsigned i=0;i<16;++i) workers.emplace_back([&,i] {
        ++entered; while(entered.load()!=16) std::this_thread::yield();
        assert(!lazy_tryalloc(&process,base+i*PAGE_SIZE));
        assert(!lazy_tryalloc(&process,base)); // Same page may have been handled by another CPU.
        assert(!gate_depth && !spin_depth);
    });
    for(auto &worker:workers) worker.join();
    assert(directory.pages.size()==16 && queue.size==0 && frames.size()==16);
    clear(base,16*PAGE_SIZE);
    assert(frames.empty() && !allocations);
    workers.clear();
    for(unsigned i=0;i<8;++i) workers.emplace_back([i] {
        for(unsigned round=0;round<32;++round)
        {
            uint64_t address=base+((i*32+round)*4+32)*PAGE_SIZE;
            assert(lazy_infoalloc(&process,address,3*PAGE_SIZE,7,0x22));
            assert(!lazy_tryalloc(&process,address+PAGE_SIZE));
            clear(address,3*PAGE_SIZE);
        }
    });
    for(auto &worker:workers) worker.join();
    assert(!queue.size && !allocations && frames.empty());
    for(unsigned failure=0;failure<4;++failure)
    {
        assert(lazy_infoalloc(&process,base,3*PAGE_SIZE,7,0x22));
        if(failure==0) fail_heap=0;
        if(failure==1) fail_frame=0;
        if(failure==2) fail_queue=0;
        if(failure==3) fail_table=0;
        assert(lazy_tryalloc(&process,base+PAGE_SIZE)==-ENOMEM);
        assert(queue.size==1 && allocations==1 && frames.empty() && !gate_depth);
        assert(!lazy_tryalloc(&process,base+PAGE_SIZE));
        clear(base,3*PAGE_SIZE);
        assert(!allocations && !queue.size && frames.empty());
    }
    assert(lazy_infoalloc(&process,base,PAGE_SIZE,7,0x22));
    preemption_depth=2;
    assert(lazy_tryalloc(&process,base)==-EWOULDBLOCK && !gate_depth && allocations==1);
    preemption_depth=0;
    mm_op_lock_acquire();
    assert(!lazy_tryalloc(&process,base) && gate_depth==1); // Recurse from a VM/user-copy scope.
    lazy_free(&process);
    unmap_page_range(&directory,base,PAGE_SIZE);
    mm_op_lock_release();
    assert(!allocations && !queue.size && frames.empty());
    assert(lazy_infoalloc(&process,base,PAGE_SIZE,4,0x22));
    assert(lazy_tryalloc(&process,base)==-EACCES && frames.empty());
    clear(base,PAGE_SIZE);
    std::puts("Actual lazy faults: concurrent/repeated faults, recursive gate, zeroing and OOM rollback passed");
}
'''
        with tempfile.TemporaryDirectory(prefix='epf-lazy-') as directory:
            work = Path(directory)
            path = work / 'test.cpp'
            path.write_text(adapter + actual + cases)
            subprocess.run(['c++', '-std=c++17', '-pthread', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-no-pie', str(path),
                            '-o', str(work / 'test')], check=True)
            subprocess.run([str(work / 'test')], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1',
                                'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_page_fault_scope_can_wait_without_disabling_preemption(self):
        source = (ROOT / 'OpenXJ380/kernel/memory/page.cpp').read_text()
        prefix = function(source, 'extern "C" void handle_page_fault(').split('err:;')[0]
        prefix = prefix.replace('__asm__ volatile("mov %%cr2, %0" : "=r"(faulting_address));',
                                'faulting_address = test_fault_address; (void)frame;')
        prefix += 'err:; (void)error_msg; ++fatal_paths; scheduler_restore_depth(scheduler_depth); }'
        adapter = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
using errno_t=int;
static constexpr uint64_t PAGE_SIZE=4096;
static constexpr unsigned TASK_APPLICATION_LEVEL=3;
struct Process { unsigned task_level=TASK_APPLICATION_LEVEL; };
using pcb_t=Process *;
struct Task { pcb_t parent_group; };
using tcb_t=Task *;
struct X64_REGS {};
static Process process;
static Task task{&process};
static unsigned depth,gate,lazy_calls,stack_calls,fatal_paths,boundary_finishes;
// The fatal branch must finish before disabling preemption or entering a
// nonreturning signal/exit path; real nested exit semantics have their own test.
struct KernelBoundaryScope {
    ~KernelBoundaryScope() {}
    void finish() { assert(!depth && !gate); ++boundary_finishes; }
};
static int lazy_status;
static bool irq,no_interrupt,stack_success;
static uint64_t test_fault_address=0x40000000;
static uint64_t scheduler_disable_depth() { return depth; }
#define close_interrupt (irq=false)
#define open_interrupt (irq=true)
static void disable_scheduler() { ++depth; }
static void scheduler_restore_depth(uint64_t value) { depth=(unsigned)value; }
static Task *get_current_task() { return &task; }
static bool check_user_overflow(uint64_t address,uint64_t) { return address>=(1ULL<<47); }
static void mm_op_lock_acquire() { assert(!depth && (irq || no_interrupt)); ++gate; }
static void mm_op_lock_release() { assert(gate==1); --gate; }
static int lazy_tryalloc(pcb_t,uint64_t) { assert(!depth && gate); ++lazy_calls; return lazy_status; }
static bool try_map_user_stack_fault(Task *,uint64_t) { assert(!depth && gate); ++stack_calls; return stack_success; }
'''
        cases = r'''
int main()
{
    X64_REGS frame;
    handle_page_fault(&frame,4);
    assert(lazy_calls==1 && !stack_calls && !depth && !gate && !irq && !fatal_paths);
    lazy_status=-1; stack_success=true;
    handle_page_fault(&frame,4);
    assert(lazy_calls==2 && stack_calls==1 && !depth && !gate && !irq && !fatal_paths);
    stack_success=false;
    handle_page_fault(&frame,4);
    assert(fatal_paths==1 && !depth && !gate && boundary_finishes==1);
    unsigned before=lazy_calls;
    depth=2;
    handle_page_fault(&frame,4);
    assert(depth==2 && lazy_calls==before && !gate && fatal_paths==2);
    depth=0;
    handle_page_fault(&frame,5);
    assert(!depth && lazy_calls==before && !gate && fatal_paths==3);
    lazy_status=-13; stack_success=true;
    before=stack_calls;
    handle_page_fault(&frame,4);
    assert(stack_calls==before && !depth && !gate && fatal_paths==4 && boundary_finishes==2);
    std::puts("Actual page-fault scope: preemptible VM work, protected-fault rejection and exact depth passed");
}
'''
        with tempfile.TemporaryDirectory(prefix='epf-fault-scope-') as directory:
            work = Path(directory)
            (work / 'test.cpp').write_text(adapter + prefix + cases)
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', str(work / 'test.cpp'),
                            '-o', str(work / 'test')], check=True)
            subprocess.run([str(work / 'test')], check=True, timeout=15)
