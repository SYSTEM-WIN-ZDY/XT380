"""Run the production AP cache policy against traced privileged-register adapters."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class CpuCacheInitTests(unittest.TestCase):
    def test_restore_matches_bsp_and_clears_init_cache_disable_bits(self):
        source = (ROOT / 'OpenXJ380/kernel/cpu/mtrr.cpp').read_text()
        source = '\n'.join(line for line in source.splitlines() if not line.startswith('#include'))
        replacements = {
            'uint64_t cache_read_cr0(': 'uint64_t cache_read_cr0() { return cr0; }',
            'void cache_write_cr0(': 'void cache_write_cr0(uint64_t v) { cr0 = v; events.push_back({0, v}); }',
            'uint64_t cache_read_cr4(': 'uint64_t cache_read_cr4() { return cr4; }',
            'void cache_write_cr4(': 'void cache_write_cr4(uint64_t v) { cr4 = v; events.push_back({4, v}); }',
            'void cache_flush_tlb(': 'void cache_flush_tlb() { events.push_back({3, 0}); }',
            'void cache_flush(': 'void cache_flush() { events.push_back({1, 0}); }',
            '[[noreturn]] void cache_init_failed(': '[[noreturn]] void cache_init_failed() { throw 1; }',
        }
        for signature, replacement in replacements.items():
            source = source.replace(function(source, signature), replacement)
        adapter = r'''
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <map>
#include <utility>
#include <vector>
static uint64_t storage[2 * 255 + 12];
uint64_t *saved_mtrrs = storage;
static uint32_t feature_bits;
static uint64_t cr0, cr4;
static std::map<uint32_t,uint64_t> msrs;
static std::vector<std::pair<uint32_t,uint64_t>> events;
static std::vector<uint32_t> reads;
static void asm_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{ assert(leaf==1 && !subleaf); *a=*b=*c=0; *d=feature_bits; }
static uint64_t rdmsr(uint32_t index)
{
    assert(msrs.count(index)); // Reading unsupported fixed/PAT/MTRR MSRs would #GP.
    reads.push_back(index);
    return msrs.at(index);
}
static void wrmsr(uint32_t index, uint64_t value)
{
    assert(msrs.count(index));
    assert((cr0 & (3ULL<<29)) == (1ULL<<30)); // All type writes occur with cache fills disabled.
    assert(!(cr4 & (1ULL<<7))); // Include global entries in invalidation.
    assert(!events.empty() && events.front().first==0);
    assert(events.size()>=4 && events[1].first==1 && events[2].first==4 && events[3].first==3);
    msrs[index]=value;
    events.push_back({index,value});
}
'''
        cases = r'''
static void fails_before_mutation()
{
    events.clear();
    try { mtrr_restore(); assert(false); } catch(int) {}
    assert(events.empty());
}
int main()
{
    fails_before_mutation();
    for(bool has_mtrr : {false,true})
    for(bool has_pat : {false,true})
    for(bool fixed : {false,true})
    for(unsigned variables : {0u,8u,255u})
    for(bool enabled : {false,true})
    {
        if(!has_mtrr && (fixed || variables || enabled)) continue;
        feature_bits=(has_mtrr ? 1U<<12 : 0) | (has_pat ? 1U<<16 : 0);
        msrs.clear(); reads.clear(); events.clear();
        if(has_mtrr)
        {
            msrs[0xfe]=variables | (fixed ? 1ULL<<8 : 0);
            for(unsigned i=0;i<variables*2;++i) msrs[0x200+i]=0x100000ULL+i;
            if(fixed) for(uint32_t reg : fixed_mtrrs) msrs[reg]=0x0606060606060606ULL+reg;
            msrs[0x2ff]=6 | (fixed ? 1ULL<<10 : 0) | (enabled ? 1ULL<<11 : 0);
        }
        if(has_pat) msrs[0x277]=0x0007040600010406ULL; // Deliberately differs from reset PAT.
        auto bsp=msrs;
        mtrr_save();
        assert(events.empty() && msrs==bsp);
        if(has_mtrr) assert(storage[variables*2+11]==bsp.at(0x2ff)); // Save exact enable policy.
        for(uint64_t entry_cr0 : {0xe0000013ULL,0x80010033ULL})
        for(uint64_t entry_cr4 : {0x50620ULL,0x506a0ULL})
        {
            msrs=bsp;
            for(auto &item:msrs) if(item.first!=0xfe) item.second=0; // An AP starts without BSP types.
            cr0=entry_cr0; cr4=entry_cr4;
            reads.clear(); events.clear();
            mtrr_restore();
            assert(cr0==(entry_cr0 & ~(3ULL<<29)));
            assert(cr4==entry_cr4 && msrs==bsp);
            assert(events[0]==std::make_pair(0u,uint64_t((entry_cr0 | (1ULL<<30)) & ~(1ULL<<29))));
            size_t n=events.size();
            assert(events[n-4].first==1 && events[n-3].first==3);
            assert(events[n-2]==std::make_pair(4u,entry_cr4));
            assert(events[n-1]==std::make_pair(0u,uint64_t(entry_cr0 & ~(3ULL<<29))));
        }
        feature_bits ^= 1U<<12;
        fails_before_mutation();
    }
    // A different AP variable-MTRR count cannot index the BSP-sized boot buffer.
    feature_bits=(1U<<12); msrs={{0xfe,8},{0x2ff,0x806}};
    for(unsigned i=0;i<16;++i) msrs[0x200+i]=0;
    mtrr_save(); msrs[0xfe]=9; fails_before_mutation();
    puts("AP cache policy: exact MTRR/PAT restore, optional features, INIT CD/NW and ordering passed");
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-cpu-cache-') as temporary:
            work = Path(temporary)
            (work / 'cache.cpp').write_text(adapter + source + cases)
            binary = work / 'cache'
            subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-O2', '-g', '-Wall', '-Wextra',
                            '-Werror', '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-no-pie',
                            str(work / 'cache.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=20, env={**os.environ,
                           'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_aps_restore_cache_types_before_timer_and_task_publication(self):
        source = (ROOT / 'OpenXJ380/kernel/smp/smp.cpp').read_text()
        ap = function(source, 'extern "C" void apu_entry(')
        self.assertLess(ap.index('disable_intr();'), ap.index('mtrr_restore();'))
        self.assertLess(ap.index('init_cpu();'), ap.index('mtrr_restore();'))
        self.assertLess(ap.index('mtrr_restore();'), ap.index('init_lApic();'))
        self.assertLess(ap.index('mtrr_restore();'), ap.index('info->current_task'))
        startup = function(source, 'void init_smp(')
        self.assertLess(startup.index('mtrr_save();'), startup.index('start_ap('))


if __name__ == '__main__':
    unittest.main()
