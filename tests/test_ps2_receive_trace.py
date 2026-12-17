"""Exercise bounded IRQ diagnostics, real packet/queue correlation and policy latch."""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest
from test_graphics_mouse_input import function_source
from test_graphics_input_queue import LOCK_ADAPTER

ROOT = Path(__file__).resolve().parents[1]
ENV = {**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0', 'UBSAN_OPTIONS': 'halt_on_error=1'}

class ReceiveTraceTests(unittest.TestCase):
    def compile_run(self, code, sources=(), headers=None):
        with tempfile.TemporaryDirectory(prefix='xj380-rx-tests-') as tmp:
            work=Path(tmp)
            for path,text in (headers or {}).items():
                p=work/path;p.parent.mkdir(parents=True,exist_ok=True);p.write_text(text)
            (work/'test.cpp').write_text(code)
            binary=work/'test'
            subprocess.run(['g++','-std=c++17','-O2','-g','-Wall','-Wextra','-Werror','-pthread',
                            '-fsanitize=address,undefined','-fno-omit-frame-pointer','-fno-pie','-no-pie',
                            '-I',str(work),'-idirafter',str(ROOT/'include'),str(work/'test.cpp'),
                            *(str(ROOT/p) for p in sources),'-o',str(binary)],check=True,timeout=90)
            result=subprocess.run([binary],check=True,capture_output=True,text=True,timeout=60,env=ENV)
            return result.stdout

    def test_production_policy_epochs_start_after_desktop_and_do_not_replay(self):
        self.compile_run(r'''
#include <graphics/cadence_policy.h>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <string>
static std::string output;
void write_serial_fmt(const char *,...){}
void graphics_diagnostics_printf(const char *fmt,...)
{
    char bytes[1024];va_list args;va_start(args,fmt);
    const int n=vsnprintf(bytes,sizeof(bytes),fmt,args);va_end(args);
    assert(n>0 && n<int(sizeof(bytes)));output+=bytes;
}
int main()
{
    graphics_cadence_callback_record(10,100000,false,0);
    graphics_cadence_service(90000000000ULL,false);
    assert(output.empty());
    graphics_cadence_service(100000000000ULL,true);
    assert(output.find("phase=0 requested=0")!=std::string::npos);
    assert(output.find("GPU_CALLBACK")==std::string::npos); // discard boot measurements
    assert(graphics_cadence_policy_identity()==0);
    graphics_cadence_policy_latched(0,1);
    assert(graphics_cadence_policy_identity()==0);
    graphics_cadence_service(105000000000ULL,true);
    assert(graphics_cadence_policy_requested()==1 && graphics_cadence_policy_identity()==0);
    graphics_cadence_policy_latched(1,2);
    assert(graphics_cadence_policy_identity()==3 && graphics_cadence_policy_applied()==1);
    graphics_cadence_policy_latched(1,3);
    assert(graphics_cadence_policy_identity()==3);
    graphics_cadence_service(125000000000ULL,true);
    graphics_cadence_policy_latched(0,4);
    assert(graphics_cadence_policy_identity()==4);
    graphics_cadence_service(145000000000ULL,true);
    graphics_cadence_policy_latched(1,5);
    assert(graphics_cadence_policy_identity()==7);
    graphics_cadence_service(165000000000ULL,true);
    graphics_cadence_policy_latched(0,6);
    assert(graphics_cadence_policy_identity()==8);
    const auto size=output.size();
    graphics_cadence_service(105000000000ULL,true);
    assert(graphics_cadence_policy_requested()==0 && output.size()==size);
    graphics_cadence_callback_record(100,400,false,0);
    graphics_cadence_callback_record(100,700,true,1);
    graphics_cadence_service(166000000000ULL,true);
    assert(output.find("polls=1 submits=0 poll_max_ns=300")!=std::string::npos);
    assert(output.find("polls=0 submits=1 poll_max_ns=0 submit_max_ns=600")!=std::string::npos);
}
''',['graphics/cadence_policy.cpp'])

    def test_ring_pressure_concurrency_and_monotonic_policy(self):
        self.compile_run(r'''
#include <ps2/receive_trace.h>
#include <graphics/cadence_policy.h>
#include <atomic>
#include <cassert>
#include <thread>
#include <vector>
int main()
{
    auto *ring = new Ps2ReceiveRing;
    Ps2ReceiveSample row{};
    for(unsigned i=0;i<ring->Capacity;++i) { row.sequence=ring->next_sequence(); row.begin_ns=row.sequence*17; assert(ring->push(row)); }
    assert(!ring->push(row) && ring->take_lost()==1);
    for(unsigned i=0;i<ring->Capacity;++i) { assert(ring->pop(row)); assert(row.sequence==i+1 && row.begin_ns==row.sequence*17); }
    assert(!ring->pop(row));
    std::atomic<unsigned> done{};
    std::atomic<uint64_t> accepted{};
    std::vector<std::thread> writers;
    for(unsigned i=0;i<4;++i) writers.emplace_back([&]{for(unsigned n=0;n<20000;++n){
        Ps2ReceiveSample value{};value.sequence=ring->next_sequence();value.begin_ns=value.sequence*17;
        value.end_ns=value.begin_ns+1;if(ring->push(value))++accepted;
    }++done;});
    uint64_t popped=0;
    while(done!=4) if(ring->pop(row)) {assert(row.begin_ns==row.sequence*17 && row.end_ns==row.begin_ns+1);++popped;}
    for(auto &w:writers) w.join();
    while(ring->pop(row)) {assert(row.begin_ns==row.sequence*17);++popped;}
    assert(popped==accepted && popped+ring->take_lost()==80000);
    delete ring;
    gpu::CadenceSchedule schedule;
    assert(schedule.update(100,false)==0);
    assert(schedule.update(100,true)==0);
    assert(schedule.update(5000000100ULL,true)==1 && schedule.policy(1)==1);
    assert(schedule.update(100,true)==1); // backward time cannot replay phases
    assert(schedule.update(25000000100ULL,true)==2 && schedule.policy(2)==0);
    assert(schedule.update(45000000100ULL,true)==3 && schedule.policy(3)==1);
    assert(schedule.update(65000000100ULL,true)==4 && schedule.policy(4)==0);
    assert(schedule.update(65000000100ULL,true)==4);
}
''')

    def test_exact_decoder_irq_identity_to_actual_queue(self):
        source=(ROOT/'driver/ps2/mouse.cpp').read_text()
        code=r'''
#include <graphics/raw_input.h>
#include <cpu/lock.h>
#include <cassert>
#include <cstdint>
#include <cstdio>
enum { Standard, OnlyScroll, FiveButton };
static int type=Standard;
static struct {uint8_t buf[4]{},phase=1;int x{},y{};void *sht_now{};} ms_dec;
static uint64_t ps2_current_irq_sequence,ps2_current_irq_ns,ps2_current_input_sequence;
static uint64_t ps2_current_irq_identity;
uint64_t nanoTime(){return ps2_current_irq_ns+7;}
'''+function_source(source,'bool mousedecode(')+r'''
int main()
{
    for(unsigned packet=0;packet<2000;++packet)
    {
        ps2_current_irq_sequence=packet*3+1;ps2_current_irq_ns=1000000000ULL+packet*5000000ULL;
        assert(!mousedecode(0x08));++ps2_current_irq_sequence;++ps2_current_irq_ns;
        assert(!mousedecode(3));++ps2_current_irq_sequence;++ps2_current_irq_ns;
        assert(mousedecode(4));
        GraphicsRawInput event{};assert(graphics_input_pop(&event));
        assert(event.dx==3 && event.dy==-4 && event.ps2_irq_sequence==packet*3+3);
        assert(event.ps2_irq_ns==ps2_current_irq_ns && event.timestamp_ns==event.ps2_irq_ns+7);
        assert(event.sequence==ps2_current_input_sequence && event.source==0);
    }
    assert(!mousedecode(0xc8) && ms_dec.phase==1); // preserve legacy overflow rejection
}
'''
        self.compile_run(code,['graphics/raw_input.cpp'],{
            'cpu/lock.h':LOCK_ADAPTER,
            'graphics/cadence_policy.h':'#pragma once\n#include <stdint.h>\ninline uint64_t graphics_cadence_policy_identity(){return 0;}\n'})

    def test_production_emitter_counts_routing_and_redacts_keyboard(self):
        code=r'''
#include <ps2/receive_trace.h>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>
#include <proto.hpp>
static uint64_t clock_ns=1000000000ULL;
uint64_t nanoTime(){return clock_ns;}
uint64_t graphics_cadence_policy_identity(){return 0;}
static std::vector<std::string> rows;
void graphics_diagnostics_printf(const char *fmt,...){
 char bytes[1024];va_list a;va_start(a,fmt);int n=vsnprintf(bytes,sizeof(bytes),fmt,a);va_end(a);
 assert(n>0 && n<int(sizeof(bytes)));rows.emplace_back(bytes);
}
int main()
{
    for(unsigned n=0;n<3;++n){auto r=ps2_receive_begin(12,0x21,8,n+1,false);r.sequence=r.sequence;
        ++clock_ns;ps2_receive_end(r,n==2?1:n+2,n==2,n==2?10:0);clock_ns+=10000;}
    auto key=ps2_receive_begin(1,1,0x35,0,false);ps2_receive_end(key,0,false,0);
    auto wrong=ps2_receive_begin(12,1,0x61,1,false);ps2_receive_end(wrong,1,false,0);
    ps2_receive_report(2000000000ULL);
    assert(rows.front().find("irq1=1 irq12=4 aux=3")!=std::string::npos);
    assert(rows.front().find("wrong=1")!=std::string::npos && rows.front().find("packets=1")!=std::string::npos);
    for(const auto &r:rows) if(r.find("PS2_BYTE")!=std::string::npos && r.find("status=1 ")!=std::string::npos)
        assert(r.find("byte=0 ")!=std::string::npos);
    assert(rows.back().find("PS2_RX_END report=1")!=std::string::npos);
    for (const auto &r: rows) fputs(r.c_str(), stdout);
}
'''
        output = self.compile_run(code,['graphics/ps2_receive_trace.cpp'],{
            'proto.hpp':'#pragma once\n#include <stdint.h>\nuint64_t nanoTime();\nstruct PROCESSOR_INFO;\nPROCESSOR_INFO *get_current_cpu();\n',
            'smp/smp.h':'#pragma once\n#include <stdint.h>\nstruct PROCESSOR_INFO { uint64_t processor_id; };\n'})
        from analyze_ps2_cadence import analyze
        from test_analyze_input_trace import event, report
        row = event(10, capture=1000020002)
        row.update(irq_seq=3, irq_ns=1000020002, policy=0, epoch=0)
        result = analyze(output + report(1, [row]))
        self.assertEqual(result['status'], 'PASS', result['errors'])
        self.assertEqual(result['correlations'][0]['irq_seq'], 3)


if __name__=='__main__':unittest.main()
