# SPDX-License-Identifier: Apache-2.0
"""Actual factory coordinator, both native children, device registry and mutex.

Only platform IRQ/TCB/VFS block-storage operations are host seams. The complete
native ext4 formatter/importer/verifier and existing FatFs execute unchanged.
Synthetic ELF/MZ records are structural fixtures, not bootable OS images.
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import unittest

from test_block_access import function
import test_installer_esp as esp_fixture

ROOT = Path(__file__).resolve().parents[1]


class InstallerFactoryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        esp_fixture.InstallerEspTests.setUpClass.__func__(cls)
        work = cls.work
        platform = (ROOT/'tests/installer_esp_harness.cpp').read_text()
        # Remove the unrelated outer fixture's link wrappers. This integrated
        # suite calls real FatFs directly; its failures are block-backend cuts.
        first=platform.index('extern "C" FRESULT __real_f_sync')
        last=platform.index('static BlockAccessWindow selected;',first)
        platform=platform[:first]+platform[last:]
        declarations = """static void *factory_calloc(size_t, size_t);
size_t factory_backend_read(vfs_node_t, void *, uint64_t, size_t);
size_t factory_backend_write(vfs_node_t, void *, uint64_t, size_t);
int factory_backend_flush(vfs_node_t, size_t, void *);
"""
        platform = platform.replace('static thread_local tcb_t current;', declarations+'\nstatic thread_local tcb_t current;')
        replacements = {
            'size_t vfs_read(': 'size_t vfs_read(vfs_node_t n, void *b, uint64_t o, size_t z) { return factory_backend_read(n,b,o,z); }',
            'size_t vfs_write(': 'size_t vfs_write(vfs_node_t n, void *b, uint64_t o, size_t z) { return factory_backend_write(n,b,o,z); }',
            'int vfs_ioctl(': 'int vfs_ioctl(vfs_node_t n, size_t q, void *b) { return factory_backend_flush(n,q,b); }',
            'static int vfs_close(': 'static int vfs_close(vfs_node_t n) { assert(n && n->refcount > 1); --n->refcount; ++close_calls; return 0; }',
            'static void *observe_calloc(': 'static void *observe_calloc(size_t n,size_t z) { return factory_calloc(n,z); }',
        }
        for marker,replacement in replacements.items():
            platform = platform.replace(function(platform,marker),replacement)
        (work/'factory_esp_platform.inc').write_text(platform)
        for name in ['installer/package.h','installer/ext4_import.h','installer/ext4_verify.h',
                     'installer/esp_verify.h','installer/disk_layout.h','installer/factory.h','installer/progress.h','installer/fat32.h',
                     'fs/ext4/ext4.h','efi/root_binding.h','installer/partition_install.h','installer/partition_table.h']:
            p = work/name
            p.parent.mkdir(parents=True,exist_ok=True)
            shutil.copyfile(ROOT/'OpenXJ380/include'/name,p)
        source = (ROOT/'OpenXJ380/driver/fs/ext4/ext4.cpp').read_text()
        (work/'ext4_context.inc').write_text(function(source,'struct FormatContext')+';\n')
        start=source.index('// A dead owner')
        (work/'ext4_guard.inc').write_text(source[start:source.index('static int failure(',start)])
        markers=['static int failure(', 'static bool format_fail_io(', 'static int format_window_access(',
                 'static bool format_ready(', 'static bool format_read(', 'static bool format_write(',
                 'static bool format_flush(', 'int ext4fs_factory_ready()']
        (work/'ext4_callbacks.inc').write_text('\n'.join(function(source,m) for m in markers))
        (work/'ext4_build.inc').write_text(function(source,'struct BuildContext')+';\n'+
            '\n'.join(function(source,m) for m in ['static int build_offline(', 'int ext4fs_build_node(',
                                                    'int ext4fs_build_window('])+'\n')
        factory=(ROOT/'OpenXJ380/kernel/installer/factory.cpp').read_text()
        extracted_factory_sha=hashlib.sha256(factory.encode()).hexdigest()
        factory='\n'.join(line for line in factory.splitlines() if not line.startswith('#include'))
        save='__asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");'
        restore='__asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");'
        assert factory.count(save)==1 and factory.count(restore)==1
        factory=factory.replace(save,'flags = 0; ++host_lock_depth;').replace(restore,'(void)flags; --host_lock_depth;')
        (work/'factory_production.inc').write_text(factory)
        spec=importlib.util.spec_from_file_location('factory_encoder',ROOT/'tools/make_pak.py')
        encoder=importlib.util.module_from_spec(spec);sys.modules[spec.name]=encoder;spec.loader.exec_module(encoder)
        loader=bytearray((i*29+17)&255 for i in range(4507));loader[:2]=b'MZ'
        kernel=bytearray((i*53+19)&255 for i in range(150003));kernel[:6]=b'\x7fELF\x02\x01';kernel[18:20]=b'\x3e\x00'
        E=encoder.Entry;D=encoder.DIRECTORY;F=encoder.REGULAR
        entries=[E(b'/',D,mode=0o755,seconds=1730000000),E(b'/EFI',D),E(b'/EFI/BOOT',D),
                 E(b'/EFI/BOOT/BOOTX64.EFI',F,bytes(loader),mode=0o644),
                 E(b'/alias',encoder.HARDLINK,mode=0,link=b'/seed'),E(b'/config',D),
                 E(b'/config/README.md',F,b'native config guide\n'),E(b'/cycle',encoder.SYMLINK,b'cycle',mode=0o777),
                 E(b'/seed',F,b'full factory seed\x00\xff',mode=0o640,uid=123,gid=456,seconds=10413792000,
                   nanoseconds=123456789,xattrs=((b'user.native',bytes([0,255,73])*200),)),
                 E(b'/system',D),E(b'/system/kernel.krl',F,bytes(kernel),mode=0o644)]
        fat_entries = [e for e in entries if e.path not in (b'/', b'/EFI/BOOT/BOOTX64.EFI') and e.kind in (D, F)]
        fat_entries += [E(b'/system/boot', D), E(b'/system/boot/BOOTX64.EFI', F, bytes(loader))]
        fat_entries += [E('/config/中文长文件名称.txt'.encode(), F, b'UTF-8 native FAT32'),
                        E(b'/empty', F, b'')]
        (work/'fat32.pak').write_bytes(encoder.encode_legacy(fat_entries))
        indexed_spec = importlib.util.spec_from_file_location('factory_stream_index', ROOT/'tools/make_installer_stream_index.py')
        indexed_tool = importlib.util.module_from_spec(indexed_spec)
        indexed_spec.loader.exec_module(indexed_tool)
        crc = indexed_tool.CRC()
        try:
            with (work/'fat32.pak').open('rb') as stream:
                indexed = indexed_tool.metadata(stream, 0, (work/'fat32.pak').stat().st_size, True, crc)
            (work/'fat32-indexed.pak').write_bytes(indexed)
        finally:
            crc.close()
        for suffix, extra in [('collision', E(b'/CONFIG', D)), ('invalid', E(b'/invalid.', F, b'x'))]:
            (work/('fat32-' + suffix + '.pak')).write_bytes(encoder.encode_legacy(fat_entries + [extra]))
        cls.package=work/'input.pak';cls.package.write_bytes(encoder.encode(entries))
        (work/'missing-required.pak').write_bytes(encoder.encode([e for e in entries if e.path != b'/system/kernel.krl']))
        (work/'loader.bin').write_bytes(loader);(work/'kernel.bin').write_bytes(kernel)
        core=ROOT/'OpenXJ380/driver/fs/ext4'
        units=['native.cpp','journal.cpp','write.cpp','directory_index.cpp','directory_hash.cpp','mapping.cpp',
               'orphan.cpp','xattr.cpp','attributes.cpp','namespace.cpp','format.cpp']
        installed=ROOT/'OpenXJ380/kernel/installer'
        components=[installed/name for name in ['package.cpp','ext4_import.cpp','ext4_verify.cpp','disk_layout.cpp','esp_verify.cpp','fat32_import.cpp','partition_table.cpp']]
        cls.binary=work/'factory'
        cmd=['clang++','-std=c++17','-O1','-g','-pthread','-fsanitize=address,undefined','-fno-omit-frame-pointer',
             '-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-unused-parameter','-Wno-unused-variable',
             '-I',str(work),str(ROOT/'tests/installer_factory_harness.cpp'),
             str(ROOT/'OpenXJ380/kernel/task/mutex.cpp'),*[str(core/n) for n in units],
             *map(str,components),*[str(work/(n+'.o')) for n in ['ff','ffunicode','ffsystem','diskio']],'-o',str(cls.binary)]
        r=subprocess.run(cmd,capture_output=True,text=True)
        if r.returncode:raise AssertionError(r.stdout+r.stderr)
        cls.environment=dict(os.environ,ASAN_OPTIONS='detect_leaks=0:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
        files=[ROOT/'OpenXJ380/kernel/installer/factory.cpp',ROOT/'OpenXJ380/driver/fs/ext4/ext4.cpp',
               ROOT/'OpenXJ380/driver/block_access.cpp',ROOT/'OpenXJ380/kernel/task/mutex.cpp',
               *[ROOT/'OpenXJ380/driver/fs/fatfs'/n for n in ['fatfs.cpp','diskio.cpp','ff.cpp','ffsystem.cpp','ffunicode.cpp']],
               *[core/n for n in units],*components,ROOT/'tests/test_installer_factory.py',ROOT/'tests/installer_factory_harness.cpp']
        cls.report={'scope':__doc__,'work':str(work),'checks':[],
                    'factory_extracted_sha256':extracted_factory_sha,
                    'source_sha256':{str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in files}}
        (work/'compile.json').write_text(json.dumps(cmd,indent=2)+'\n')

    def scenario(self,name,*args):
        r=subprocess.run([str(self.binary),name,str(self.work),str(self.package),*map(str,args)],
                         env=self.environment,capture_output=True,text=True,timeout=60)
        self.assertEqual(r.returncode,0,r.stdout+r.stderr)
        self.report['checks'].append({'scenario':name,'arguments':args,'stdout':r.stdout.strip()})
        self.report['final_source_sha256']={p:hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in self.report['source_sha256']}
        self.report['sources_unchanged']=(self.report['final_source_sha256']==self.report['source_sha256'] and
            self.report['factory_extracted_sha256']==self.report['source_sha256']['OpenXJ380/kernel/installer/factory.cpp'])
        (self.work/'factory-results.json').write_text(json.dumps(self.report,indent=2)+'\n')
        return r

    def test_partition_install_preserves_unselected_data_and_reuses_esp(self):
        for scenario in ('partition-fresh', 'partition-reuse', 'partition-stale', 'partition-boot-entry-failure'):
            with self.subTest(scenario=scenario):
                self.scenario(scenario)
                if scenario in ('partition-fresh', 'partition-reuse'):
                    for suffix, command in (('root', ['e2fsck', '-fn']), ('esp', ['fsck.fat', '-n'])):
                        checked = subprocess.run([*command, str(self.work / (scenario + '-' + suffix + '.img'))],
                                                 capture_output=True)
                        self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)
                    esp = self.work / (scenario + '-esp.img')
                    for source, target in (('loader.bin', 'EFI/XJ380/BOOTX64.EFI'), ('kernel.bin', 'EFI/XJ380/kernel.krl'),
                                            (scenario + '-binding.bin', 'EFI/XJ380/root.bin')):
                        checked = subprocess.run(['mtype', '-i', str(esp), '::/' + target], check=True, capture_output=True)
                        self.assertEqual(checked.stdout, (self.work / source).read_bytes())

    def linux(self,tag,activated):
        for name,tool in [('root','e2fsck'),('esp','fsck.fat')]:
            cmd=[tool,'-fn' if name=='root' else '-n',str(self.work/(tag+'-'+name+'.img'))]
            r=subprocess.run(cmd,capture_output=True);(self.work/(tag+'-'+name+'-fsck.log')).write_bytes(r.stdout+r.stderr)
            self.assertEqual(r.returncode,0,r.stdout+r.stderr)
        esp=self.work/(tag+'-esp.img')
        for source,path in [('loader.bin','/EFI/BOOT/BOOTX64.EFI'),('kernel.bin','/system/kernel.krl')]:
            r=subprocess.run(['mtype','-i',str(esp),'::'+path],capture_output=True)
            self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout,(self.work/source).read_bytes())
        r=subprocess.run(['mtype','-i',str(esp),'::/EFI/XJ380/root.bin'],capture_output=True)
        self.assertEqual(r.returncode,0,r.stderr)
        expected=(self.work/(tag+'-binding.bin')).read_bytes() if activated else bytes(96)
        self.assertEqual(r.stdout,expected)
        root=self.work/(tag+'-root.img')
        r=subprocess.run(['debugfs','-R','cat /system/kernel.krl',str(root)],capture_output=True)
        self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout,(self.work/'kernel.bin').read_bytes())
        self.report.setdefault('linux',[]).append({'tag':tag,'activated':activated,'root_fsck':0,'esp_fsck':0,'payloads_exact':True})
        (self.work/'factory-results.json').write_text(json.dumps(self.report,indent=2)+'\n')

    def test_complete_actual_two_children_and_linux_readback(self):
        self.scenario('success');self.linux('success',True)

    def test_fat32_root_actual_import_full_readback_and_preflight(self):
        self.scenario('fat32-success')
        for part in ('root', 'esp'):
            image = self.work / ('fat32-success-' + part + '.img')
            result = subprocess.run(['fsck.fat', '-n', str(image)], capture_output=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run(['mtype', '-i', str(image), '::/system/kernel.krl'], capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, (self.work/'kernel.bin').read_bytes())
        root = self.work / 'fat32-success-root.img'
        result = subprocess.run(['mtype', '-i', str(root), '::/system/boot/BOOTX64.EFI'], capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, (self.work/'loader.bin').read_bytes())
        result = subprocess.run(['mtype', '-i', str(root), '::/EFI/BOOT/BOOTX64.EFI'], capture_output=True)
        self.assertNotEqual(result.returncode, 0, 'the FAT32 root must not have a competing default EFI entry')
        esp = self.work / 'fat32-success-esp.img'
        result = subprocess.run(['mtype', '-i', str(esp), '::/EFI/BOOT/BOOTX64.EFI'], capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, (self.work/'loader.bin').read_bytes())
        self.scenario('fat32-refuse')

    def test_preflight_resource_identity_and_child_readiness_zero_io(self):
        for name in ['preflight','huge_esp','allocation','readiness']:
            with self.subTest(name=name):self.scenario(name)

    def test_indexed_fat32_actual_factory_and_source_failures(self):
        self.scenario('fat32-stream-success')
        for part in ('root', 'esp'):
            image = self.work / ('fat32-stream-success-' + part + '.img')
            result = subprocess.run(['fsck.fat', '-n', str(image)], capture_output=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run(['mtype', '-i', str(image), '::/system/kernel.krl'], capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, (self.work/'kernel.bin').read_bytes())
        for suffix in ('preflight-error', 'preflight-corrupt', 'copy-error', 'copy-corrupt'):
            with self.subTest(suffix=suffix): self.scenario('fat32-stream-' + suffix)

    def test_late_builder_allocation_failure_quarantines_without_binding(self):
        self.scenario('late_builder_allocation')

    def test_selected_first_backend_failures_stop_without_cleanup(self):
        baseline = next((entry for entry in self.report['checks'] if entry['scenario'] == 'success'), None)
        if baseline is None:
            self.scenario('success')
            baseline = self.report['checks'][-1]
        # Descriptor-block caching changes the request count. Keep the late
        # read cut tied to the real successful trace instead of a stale index.
        import re
        late_read = int(re.search(r' R=(\d+)', baseline['stdout']).group(1)) - 1
        self.assertGreater(late_read, 1)
        totals = {kind: int(re.search(r' ' + kind + r'=(\d+)', baseline['stdout']).group(1)) for kind in ('R', 'W', 'F')}
        cuts = [('F', 1), ('W', 1), ('R', 1), ('F', 3), ('W', 1035), ('F', 5), ('R', late_read)]
        cuts += [(kind, max(1, totals[kind] // 2)) for kind in ('W', 'F')]
        cuts += [(kind, totals[kind] - 1) for kind in ('W', 'F')]
        for kind,index in cuts:
            with self.subTest(kind=kind,index=index):self.scenario('io_error',kind,index)

    def test_activation_write_flush_and_readback_ambiguity(self):
        for operation,persist in [('activation_write',0),('activation_write',1),('activation_flush',0),('activation_flush',1),('activation_read',1)]:
            with self.subTest(operation=operation,persist=persist):
                tag=operation+'-'+str(persist);self.scenario(operation,persist);self.linux(tag,bool(persist))
        self.scenario('reuse_cut');self.linux('reuse_cut-0',False)


if __name__=='__main__':unittest.main()
