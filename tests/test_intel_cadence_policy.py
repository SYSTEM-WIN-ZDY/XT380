"""Use the actual native adapter to switch requests while a batch is in flight."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
ROOT=Path(__file__).resolve().parents[1]
class CadencePolicyTests(unittest.TestCase):
 def test_only_next_batch_adopts_requested_policy(self):
  with tempfile.TemporaryDirectory(prefix='xj380-policy-latch-') as tmp:
   work=Path(tmp);cpp=work/'test.cpp';binary=work/'test'
   harness=(ROOT/'tests/intel_skylake_device_harness.cpp').read_text()
   before,after=harness.rsplit('}',1)
   (work/'policy_harness.inc').write_text(before+'    return 0;\n}'+after)
   cpp.write_text(r'''
#define main old_harness_main
#include "policy_harness.inc"
#undef main
extern uint8_t graphics_cadence_test_policy;
static void check(uint8_t policy)
{
    Device d;d.registers[0x229c]=0;
    gpu::SkylakeBackend backend;auto io=d.io();
    assert(backend.initialize(d.descriptor(),&io)==G2D_OK && backend.install()==G2D_OK);
    const G2DSurfaceDesc desc{16,12,64,G2D_RGBA8888,G2D_ALPHA_STRAIGHT};
    void *src{},*dst{};
    assert(registered_ops.single.create_surface(&backend,&desc,&src)==G2D_OK);
    assert(registered_ops.single.create_surface(&backend,&desc,&dst)==G2D_OK);
    G2DDriverOperation ops[4]{};
    for(unsigned i=0;i<4;++i)ops[i]={sizeof(G2DDriverOperation),i%2?G2D_OP_COMPOSITE:G2D_OP_FILL,
       i%2?uint32_t(G2D_BLEND_LEGACY_SHEET):0U,dst,i%2?src:nullptr,{0,0,16,12},0,0,{29,73,113,251},0};
    for(unsigned batch=0;batch<2;++batch)
    {
        const uint8_t selected=batch?1-policy:policy;
        graphics_cadence_test_policy=selected;
        d.autonomous_latency=2000000;
        G2DDriverFence ticket{100+batch,1};
        assert(registered_ops.submit_batch(&backend,ops,4,ticket)==G2D_PENDING);
        // Change desired mode before the first engine acknowledgement.
        graphics_cadence_test_policy=1-selected;
        Device::sleep(&d,2000000);
        const auto begin=d.clock;
        auto status=registered_ops.single.poll_fence(&backend,ticket);
        const auto elapsed=d.clock-begin;
        assert(status==G2D_PENDING);
        if(selected)assert(elapsed<200000);else assert(elapsed>=200000);
        for(unsigned n=0;n<100 && status==G2D_PENDING;++n)
        {
            Device::sleep(&d,4000000);
            status=registered_ops.single.poll_fence(&backend,ticket);
        }
        assert(status==G2D_OK);
        const auto writes=d.writes.size();
        assert(registered_ops.single.poll_fence(&backend,ticket)==G2D_OK && writes==d.writes.size());
    }
    d.autonomous_latency=0;
    graphics_cadence_test_policy=0;
    assert(g2d_unregister_driver(&backend)==G2D_OK && d.memory.empty() && d.table==d.original);
}
int main(){check(0);check(1);puts("PASS next-batch policy latch, in-flight completion and fence idempotence");}
''')
   gpu=ROOT/'kmod/gpu/intel'
   subprocess.run(['g++','-std=c++17','-O2','-g','-Wall','-Wextra','-Werror','-fno-builtin',
    '-fsanitize=address,undefined','-fno-omit-frame-pointer','-fno-pie','-no-pie',
    '-I',str(ROOT/'tests'),'-I',str(gpu),'-idirafter',str(ROOT/'include'),'-idirafter',str(ROOT/'OpenXJ380/include'),str(cpp),
    *(str(gpu/p) for p in ['intel_skylake_backend.cpp','intel_skylake_device.cpp','intel_skylake_ring.cpp',
      'intel_skylake_display.cpp','intel_skylake_cursor.cpp','intel_memory.cpp','intel_skylake_compute.cpp',
      'intel_skylake_render.cpp','intel_command.cpp']),str(ROOT/'kmod/graphics/managed_compositor.cpp'),
    str(ROOT/'tests/graphics_perf_disabled.cpp'),
    *(str(ROOT/'kernel/graphics2d'/p) for p in ['surface.cpp','cpu.cpp','driver.cpp','execution.cpp']),
    '-Wl,--wrap=g2d_register_driver3','-Wl,--wrap=g2d_register_display','-o',str(binary)],check=True,timeout=150)
   subprocess.run([binary],check=True,timeout=90,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=0','UBSAN_OPTIONS':'halt_on_error=1'})
if __name__=='__main__':unittest.main()
