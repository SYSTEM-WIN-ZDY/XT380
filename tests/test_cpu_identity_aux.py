"""Exercise production RDPID identity/publication with register-only adapters."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CpuIdentityAuxTests(unittest.TestCase):
    def test_all_cpu_publication_and_identity_fallback(self):
        source = (ROOT / 'OpenXJ380/kernel/smp/smp.cpp').read_text()
        start = source.index('size_t try_local_cpu_index()')
        end = source.index('uint64_t get_cpu_num()', start)
        identity = source[start:end]
        stack_start = source.index('void set_kernel_stack(uint64_t rsp)')
        stack = source[stack_start:source.index('void init_smp(', stack_start)]
        header = (ROOT / 'OpenXJ380/kernel/smp/identity_aux.h').read_text()
        hardware = 'asm volatile("rdpid %0" : "=r"(value) :: "memory");'
        self.assertEqual(header.count(hardware), 1)
        header = header.replace(hardware, 'value = mock_cpu_identity_aux_read();')
        with tempfile.TemporaryDirectory(prefix='xj380-cpu-aux-') as temporary:
            work = Path(temporary)
            (work / 'identity_aux.inc').write_text(header)
            (work / 'current_cpu.inc').write_text(identity)
            (work / 'kernel_stack.inc').write_text(stack)
            binary = work / 'identity-aux'
            subprocess.run([os.environ.get('CXX','clang++'),'-std=c++17','-Wall','-Wextra','-Werror',
                '-g','-O1','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I',str(work),
                str(ROOT / 'tests/cpu_identity_aux_harness.cpp'),'-o',str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10,
                env={**os.environ,'ASAN_OPTIONS':'detect_leaks=0:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})

    def test_aux_setup_does_not_change_entry_abi_or_early_boot_lookup(self):
        source = (ROOT / 'OpenXJ380/kernel/smp/smp.cpp').read_text()
        ap = source[source.index('extern "C" void apu_entry('):source.index('bool start_ap(')]
        self.assertLess(ap.index('mtrr_restore();'),ap.index('prepare_cpu_identity_aux(info);'))
        self.assertLess(ap.index('prepare_cpu_identity_aux(info);'),ap.index('enable_intr();'))
        bsp = source[source.index('void init_smp('):]
        self.assertLess(bsp.index('prepare_cpu_identity_aux(get_current_cpu());'),
                        bsp.index('finish_cpu_identity_aux_topology();'))
        self.assertEqual(source.count('finish_cpu_identity_aux_topology();'),1)
        body = source[source.index('PROCESSOR_INFO *get_current_cpu()'):source.index('uint64_t get_cpu_num()')]
        self.assertLess(body.index('if (xsi == NULL)'),body.index('current_cpu_from_aux()'))
        self.assertNotIn('rdmsr(',body)
        self.assertNotIn('wrmsr(',body)
        self.assertNotIn('gsbase',body.split('// IRQs',1)[0].lower())


if __name__ == '__main__':
    unittest.main()
