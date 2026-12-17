# SPDX-License-Identifier: Apache-2.0
"""Native journal/namespace tests on disposable images; host tools stay separate."""
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest
from ntfs_metadata_fixture import attributes, record, resident_mft_bitmap, runs, stream, index_keys, unpack, pack

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT/'OpenXJ380/driver/fs/ntfs'


class NtfsMetadataTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ('g++', 'mkntfs', 'ntfscp', 'ntfscat'):
            if not shutil.which(tool): raise unittest.SkipTest('missing separate host tool '+tool)
        cls.temporary = tempfile.TemporaryDirectory(prefix='xj380-ntfs-metadata-')
        cls.work = Path(cls.temporary.name)
        cls.binary = cls.work/'metadata'
        subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror','-O1','-g',
                        '-fsanitize=address,undefined','-fno-pie','-no-pie','-I',str(CORE),
                        *(str(CORE/name) for name in ('native.cpp','names.cpp','journal.cpp','write.cpp','recovery.cpp','recovery_actions.cpp')),
                        str(ROOT/'tests/native_ntfs_metadata_harness.cpp'),'-o',str(cls.binary)],check=True)
        cls.base = cls.work/'base.img'
        with cls.base.open('wb') as f: f.truncate(16*1024*1024)
        subprocess.run(['mkntfs','-F','-Q','-s','512','-c','4096',str(cls.base)],check=True,capture_output=True)
        cls.data = bytes(i % 251 for i in range(12000))
        source = cls.work/'source';source.write_bytes(cls.data)
        subprocess.run(['ntfscp',str(cls.base),str(source),'/data.bin'],check=True,capture_output=True)
        cls.original = cls.base.read_bytes()

    @classmethod
    def tearDownClass(cls): cls.temporary.cleanup()

    def prepare(self, data=None):
        image = self.work/'case.img';image.write_bytes(self.original if data is None else data);return image

    def execute(self, image, operation, *args):
        result = subprocess.run([str(self.binary),str(image),operation,*args],capture_output=True,text=True,
                                timeout=240,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:abort_on_error=1',
                                                 'UBSAN_OPTIONS':'halt_on_error=1:print_stacktrace=1'})
        self.assertEqual(result.returncode,0,result.stdout+result.stderr)
        return json.loads(result.stdout)

    def cat(self, image, path):
        return subprocess.run(['ntfscat',str(image),path],capture_output=True)

    def test_independent_resize_and_extended_write_readback(self):
        for operation, expected in [('grow',self.data+bytes(8000)),('shrink',self.data[:17]),
                                    ('pwrite',self.data+bytes(2000)+b'\xb6'*6000)]:
            with self.subTest(operation=operation):
                image=self.prepare();status=self.execute(image,operation)
                self.assertEqual(status['result'],0,status)
                actual=self.cat(image,'/data.bin');self.assertEqual(actual.returncode,0,actual.stderr)
                self.assertEqual(actual.stdout,expected)
                self.assertEqual(self.execute(image,'recover')['writes'],0)

    def test_create_delete_directory_move_and_unicode_rename(self):
        image=self.prepare()
        for operation in ('create','mkdir','move'):
            self.assertEqual(self.execute(image,operation)['result'],0)
        self.assertEqual(self.cat(image,'/new.txt').stdout,b'')
        self.assertEqual(self.cat(image,'/newdir/moved.bin').stdout,self.data)
        self.assertEqual(self.execute(image,'rmdir')['result'],-39)
        image=self.prepare()
        self.assertEqual(self.execute(image,'rename')['result'],0)
        self.assertEqual(self.cat(image,'/Renamed-中文.bin').stdout,self.data)
        self.assertNotEqual(self.cat(image,'/data.bin').returncode,0)
        image=self.prepare()
        self.assertEqual(self.execute(image,'unlink')['result'],0)
        self.assertNotEqual(self.cat(image,'/data.bin').returncode,0)
        for operation in ('mkdir','rmdir'):
            self.assertEqual(self.execute(image,operation)['result'],0)

    def test_resident_mft_bitmap_updates_both_mft_copies(self):
        image=self.prepare(resident_mft_bitmap(self.original))
        self.assertEqual(self.execute(image,'create')['result'],0)
        data=image.read_bytes();mft=struct.unpack_from('<Q',data,48)[0]*4096
        mirror=struct.unpack_from('<Q',data,56)[0]*4096
        self.assertEqual(data[mft:mft+4096],data[mirror:mirror+4096])
        self.assertEqual(self.cat(image,'/new.txt').returncode,0)

    def test_root_self_key_preserves_exact_stored_filename(self):
        image=self.prepare()
        self.assertEqual(self.execute(image,'create')['result'],0)
        data=image.read_bytes();_, root=record(data,5)
        stored=next(stream(data,a) for _,a in attributes(root) if struct.unpack_from('<I',a)[0]==0x30)
        keys=[value for _,value in index_keys(data) if value[66:].decode('utf-16-le')=='.']
        self.assertEqual(keys,[stored])

    def test_normal_4kn_mft_geometry_supports_metadata_transactions(self):
        image=self.work/'sector4096.img'
        with image.open('wb') as f:f.truncate(16*1024*1024)
        subprocess.run(['mkntfs','-F','-Q','-s','4096','-c','4096',str(image)],check=True,capture_output=True)
        source=self.work/'source';source.write_bytes(self.data)
        subprocess.run(['ntfscp',str(image),str(source),'/data.bin'],check=True,capture_output=True)
        status=self.execute(image,'pwrite')
        self.assertEqual((status['open'],status['result']),(0,0),status)
        self.assertGreater(status['writes'],0)
        self.assertEqual(self.cat(image,'/data.bin').stdout,self.data+bytes(2000)+b'\xb6'*6000)
        self.assertEqual(self.execute(image,'recover')['writes'],0)

    def test_mft_bitmap_cannot_hide_live_system_or_user_streams(self):
        target=next(ref & 0xffffffffffff for ref,value in index_keys(self.original)
                    if value[66:].decode('utf-16-le')=='data.bin')
        _, mft=record(self.original,0)
        bitmap=next(a for _,a in attributes(mft) if struct.unpack_from('<I',a)[0]==0xb0)
        for number in (0,2,6,10,target):
            with self.subTest(record=number):
                data=bytearray(self.original)
                logical=number//8
                for vcn,lcn,count in runs(bitmap):
                    if vcn*4096<=logical<(vcn+count)*4096:
                        data[lcn*4096+logical-vcn*4096] &= ~(1 << (number%8))
                        break
                else:self.fail('MFT bitmap not mapped')
                image=self.prepare(data);status=self.execute(image,'grow')
                self.assertNotEqual(status['open'],0,status)
                self.assertEqual((status['writes'],status['flushes']),(0,0))
                self.assertEqual(image.read_bytes(),data)

    def test_malformed_clean_restart_is_rejected_before_repair(self):
        image=self.prepare();self.assertEqual(self.execute(image,'create')['result'],0)
        clean=image.read_bytes();_, log_record=record(clean,2)
        log=next(a for _,a in attributes(log_record) if struct.unpack_from('<I',a)[0]==0x80)
        lcn=next(runs(log))[1];bad=bytearray(clean)
        for slot in range(2):
            at=lcn*4096+slot*4096;page=unpack(bad[at:at+4096])
            size=struct.unpack_from('<Q',page,64+24)[0]
            bits=struct.unpack_from('<I',page,64+16)[0]
            mask=(1 << (64-bits))-1
            current=struct.unpack_from('<Q',page,64)[0]
            struct.pack_into('<Q',page,64+24,size-4096)
            struct.pack_into('<Q',page,64,(current & ~mask) | (size//8-1))
            bad[at:at+4096]=pack(page)
        image=self.prepare(bad);status=self.execute(image,'recover')
        self.assertNotEqual(status['open'],0)
        self.assertEqual((status['writes'],status['flushes']),(0,0))
        self.assertEqual(image.read_bytes(),bad)

    def test_unknown_and_uncommitted_dirty_logs_never_write(self):
        image=self.prepare();status=self.execute(image,'create','flush:6','persist')
        self.assertEqual(status['result'],-5)
        dirty=image.read_bytes();_, log_record=record(dirty,2)
        log=next(a for _,a in attributes(log_record) if struct.unpack_from('<I',a)[0]==0x80)
        lcn=next(runs(log))[1]
        bad=bytearray(dirty);bad[lcn*4096+4*4096+64]^=1
        image=self.prepare(bad);before=image.read_bytes();status=self.execute(image,'recover')
        self.assertNotEqual(status['open'],0);self.assertEqual((status['writes'],status['flushes']),(0,0))
        self.assertEqual(image.read_bytes(),before)
        bad=bytearray(dirty)
        for page in range(4,164):
            at=lcn*4096+page*4096
            if bad[at:at+4]==b'RCRD' and struct.unpack_from('<I',bad,at+64+32)[0]==1 and \
               struct.unpack_from('<H',bad,at+64+48)[0]==0x1a:
                struct.pack_into('<H',bad,at+64+48,0)
                break
        else:self.fail('commit record missing')
        image=self.prepare(bad);status=self.execute(image,'recover')
        self.assertNotEqual(status['open'],0);self.assertEqual((status['writes'],status['flushes']),(0,0))
        self.assertEqual(image.read_bytes(),bad)
        image=self.prepare(dirty);self.assertEqual(self.execute(image,'recover')['open'],0)
        self.assertEqual(self.cat(image,'/new.txt').returncode,0)

    def test_legacy_native_control_records_remain_recoverable(self):
        image=self.prepare();status=self.execute(image,'create','flush:6','persist')
        self.assertEqual(status['result'],-5)
        data=bytearray(image.read_bytes());_,r=record(data,2)
        log_attr=next(a for _,a in attributes(r) if int.from_bytes(a[:4],'little')==0x80)
        log=bytearray(stream(data,log_attr));page=4;previous=0
        while log[page*4096:page*4096+4]==b'RCRD':
            p=unpack(log[page*4096:(page+1)*4096]);size=int.from_bytes(p[88:92],'little')
            pages=(size+48)//4032;wire=bytearray()
            for n in range(pages):wire+=unpack(log[(page+n)*4096:(page+n+1)*4096])[64:]
            lsn=int.from_bytes(wire[:8],'little')
            if int.from_bytes(wire[32:36],'little')==1:
                # Recreate the former emitter's 32-byte control header, absent
                # zero-data hints, restart-linked transaction and own OPEN LSN.
                d=wire[48:];op,undo,at,rd,back,ud,target,lcns=struct.unpack_from('<8H',d)
                if not lcns:
                    redo=bytes(d[at:at+rd]);old=bytes(d[back:back+ud]);at=32;back=(at+rd+7)&~7
                    d[32:]=bytes(len(d)-32);d[at:at+rd]=redo;d[back:back+ud]=old
                    struct.pack_into('<HHHH',d,4,at,rd,back,ud)
                struct.pack_into('<H',d,22,0)
                if op==0x1c:struct.pack_into('<Q',d,at+24,lsn)
                wire[48:]=d;struct.pack_into('<QQ',wire,8,previous,previous)
                struct.pack_into('<H',wire,40,int.from_bytes(wire[40:42],'little')&1)
            for n in range(pages):
                p=unpack(log[(page+n)*4096:(page+n+1)*4096]);p[64:]=wire[n*4032:(n+1)*4032]
                log[(page+n)*4096:(page+n+1)*4096]=pack(p)
            previous=lsn;page+=pages
        for vcn,lcn,count in runs(log_attr):
            data[lcn*4096:(lcn+count)*4096]=log[vcn*4096:(vcn+count)*4096]
        image.write_bytes(data);status=self.execute(image,'recover')
        self.assertEqual((status['open'],status['result']),(0,0),status)
        self.assertEqual(self.cat(image,'/new.txt').returncode,0)
        self.assertEqual(self.execute(image,'recover')['writes'],0)

    def test_all_write_flush_and_repeat_recovery_boundaries(self):
        for operation in ('create','mkdir','unlink','rename','grow','shrink','pwrite'):
            with self.subTest(operation=operation):
                result=self.execute(self.base,'matrix',operation)
                self.assertGreaterEqual(result['cases'],300)
                self.assertGreater(result['recovery_cases'],0)

    def test_mirror_updates_survive_every_failure_boundary(self):
        image=self.prepare(resident_mft_bitmap(self.original))
        result=self.execute(image,'matrix','create')
        self.assertGreater(result['recovery_cases'],22)


if __name__=='__main__': unittest.main()
