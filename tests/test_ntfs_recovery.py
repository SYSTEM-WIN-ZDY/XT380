# SPDX-License-Identifier: Apache-2.0
"""Bounded Windows-layout recovery and MFT-growth power-loss acceptance.

Fixtures are original public-format constructions, not captured Windows images.
The host NTFS tools are independent processes and are never linked into the OS.
"""
import json
import struct
import subprocess
import unittest
import test_ntfs_metadata as metadata
from ntfs_metadata_fixture import attributes, record, stream, runs, pack, unpack, resident_mft_bitmap, index_keys
from ntfs_windows_log_fixture import windows_log, repack_native_log, bitmap_losers, missing_directory_update


class NtfsRecoveryTests(unittest.TestCase):
    prepare = metadata.NtfsMetadataTests.prepare
    execute = metadata.NtfsMetadataTests.execute
    cat = metadata.NtfsMetadataTests.cat

    @classmethod
    def setUpClass(cls):
        metadata.NtfsMetadataTests.setUpClass.__func__(cls)
        image=cls.work/'windows-base.img';image.write_bytes(cls.original)
        source=cls.work/'resident';source.write_bytes(b'0123456789abcdef')
        subprocess.run(['ntfscp',str(image),str(source),'/small.txt'],check=True,capture_output=True)
        cls.windows_base=image.read_bytes()

    @classmethod
    def tearDownClass(cls): cls.temporary.cleanup()

    def recovered(self, **options):
        source,expected=windows_log(self.windows_base,**options)
        image=self.prepare(source);status=self.execute(image,'recover')
        self.assertEqual(status['open'],0,(options,status))
        self.assertEqual(self.cat(image,'/small.txt').stdout,expected,options)
        self.assertGreater(status['writes'],0)
        self.assertEqual(self.execute(image,'recover')['writes'],0)
        return image

    def test_packed_checkpoint_tables_and_transaction_outcomes(self):
        for version in (1,2):
            for tables,client_version in ((False,1),(True,0),(True,1)):
                for outcome in ('committed','active','clr'):
                    with self.subTest(version=version,tables=tables,client_version=client_version,outcome=outcome):
                        self.recovered(version=version,tables=tables,client_version=client_version,outcome=outcome)

    def test_tail_repair_ring_wrap_and_forward_discovery(self):
        for version in (1,2):
            for options in ({'tail':True},{'wrap':True},{'newer':True},
                            {'zero_redo':True},
                            {'tail':True,'wrap':True,'newer':True,'tables':True}):
                with self.subTest(version=version,**options): self.recovered(version=version,**options)

    def test_zero_log_client_sequence_and_windows_restart_offsets(self):
        # A fresh real Windows 10 client uses zero; it is not an invalid FILE
        # reference. Exercise both generations and subsequent native reopen.
        for version in (1,2):
            for outcome in ('committed','active','clr'):
                with self.subTest(version=version,outcome=outcome):
                    self.recovered(version=version,outcome=outcome,tables=True,client_sequence=0,
                                   restart_area=48,client_array=64)
        source,_=windows_log(self.windows_base,client_sequence=0,restart_area=48,client_array=64)
        image=self.prepare(source);status=self.execute(image,'recover-matrix')
        self.assertGreater(status['recovery_cases'],300,status)

    def test_windows_terminal_forget_commits_without_separate_commit_record(self):
        for version in (1,2):
            for tables in (False,True):
                with self.subTest(version=version,tables=tables):
                    self.recovered(version=version,tables=tables,outcome='forgotten',client_sequence=0,
                                   restart_area=48,client_array=64)
        source,_=windows_log(self.windows_base,outcome='forgotten',client_sequence=0)
        status=self.execute(self.prepare(source),'recover-matrix')
        self.assertGreater(status['recovery_cases'],300,status)

    def test_nonterminal_forget_and_prepared_outcomes_do_not_write(self):
        for version in (1,2):
            for outcome,error in (('nonterminal-forget',-117),('prepared-forget',-95)):
                with self.subTest(version=version,outcome=outcome):
                    source,_=windows_log(self.windows_base,version=version,outcome=outcome)
                    image=self.prepare(source);status=self.execute(image,'recover')
                    self.assertEqual(status['open'],error,status)
                    self.assertEqual((status['writes'],status['flushes']),(0,0),status)
                    self.assertEqual(image.read_bytes(),source)

    def test_unsupported_or_unresolved_recovery_never_writes(self):
        for version in (1,2):
            for options in ({'outcome':'prepared'},{'no_space':True},{'opcode':0x23}):
                with self.subTest(version=version,**options):
                    source,_=windows_log(self.windows_base,version=version,**options)
                    image=self.prepare(source);status=self.execute(image,'recover')
                    self.assertIn(status['open'],(-95,-28),status)
                    self.assertEqual((status['writes'],status['flushes']),(0,0))
                    self.assertEqual(image.read_bytes(),source)

    def test_foreign_recovery_and_repeated_power_loss(self):
        for version,outcome in ((1,'committed'),(2,'active')):
            with self.subTest(version=version,outcome=outcome):
                source,_=windows_log(self.windows_base,version=version,tables=True,outcome=outcome,wrap=True,tail=True)
                image=self.prepare(source);status=self.execute(image,'recover-matrix')
                self.assertGreater(status['cases'],300,status)
                self.assertGreater(status['recovery_cases'],300,status)

    def test_dirty_volume_flag_is_not_cleared_by_recovery(self):
        source,expected=windows_log(self.windows_base)
        source=bytearray(source);physical,volume=record(source,3)
        at,info=next((at,a) for at,a in attributes(volume) if struct.unpack_from('<I',a)[0]==0x70)
        value=struct.unpack_from('<H',info,20)[0]
        struct.pack_into('<H',volume,at+value+10,1)
        source[physical:physical+1024]=pack(volume)
        mirror=struct.unpack_from('<Q',source,56)[0]*4096+3072
        source[mirror:mirror+1024]=source[physical:physical+1024]
        image=self.prepare(source);status=self.execute(image,'recover')
        self.assertEqual(status['open'],-117,status)
        self.assertGreater(status['writes'],0)
        actual=subprocess.run(['ntfscat','-f',str(image),'/small.txt'],check=True,capture_output=True)
        self.assertEqual(actual.stdout,expected)
        self.assertEqual(self.execute(image,'recover')['writes'],0)
        _,volume=record(image.read_bytes(),3)
        info=next(a for _,a in attributes(volume) if struct.unpack_from('<I',a)[0]==0x70)
        self.assertEqual(struct.unpack_from('<H',info,struct.unpack_from('<H',info,20)[0]+10)[0],1)

    def test_replacement_epoch_preserves_newer_mft_neighbors(self):
        source,expected=windows_log(self.windows_base)
        number=next(ref & 0xffffffffffff for ref,value in index_keys(source)
                    if value[66:].decode('utf-16-le')=='data.bin')
        source=bytearray(source);at,f=record(source,number)
        _,log_record=record(source,2)
        log=next(a for _,a in attributes(log_record) if int.from_bytes(a[:4],'little')==0x80)
        raw=stream(source,log);restart=unpack(raw[:4096])
        bits=struct.unpack_from('<I',restart,64+16)[0]
        future=5 << (64-bits)
        struct.pack_into('<Q',f,8,future);source[at:at+1024]=pack(f)
        image=self.prepare(source);status=self.execute(image,'recover')
        self.assertEqual(status['open'],0,status)
        self.assertEqual(self.cat(image,'/small.txt').stdout,expected)
        result=image.read_bytes();_,neighbor=record(result,number)
        self.assertEqual(struct.unpack_from('<Q',neighbor,8)[0],future)
        _,log_record=record(result,2)
        log=next(a for _,a in attributes(log_record) if int.from_bytes(a[:4],'little')==0x80)
        restart=unpack(stream(result,log)[:4096])
        self.assertGreater(struct.unpack_from('<Q',restart,64)[0] >> (64-bits),5)

    def test_foreign_file_index_and_bitmap_snapshots(self):
        for operation in ('create','mkdir','rename','unlink','grow','shrink','pwrite'):
            image=self.prepare();baseline=self.execute(image,operation)
            self.assertEqual((baseline['open'],baseline['result']),(0,0),baseline)
            expected=image.read_bytes()
            image=self.prepare();status=self.execute(image,operation,'flush:'+str(baseline['flushes']-3),'persist')
            self.assertEqual(status['result'],-5,status)
            dirty=image.read_bytes()
            for committed in (False,True):
                with self.subTest(operation=operation,committed=committed):
                    image=self.prepare(repack_native_log(dirty,committed=committed))
                    status=self.execute(image,'recover')
                    self.assertEqual(status['open'],0,status)
                    actual=image.read_bytes()
                    self.assertEqual(self.execute(image,'recover')['writes'],0)
                    self.assertEqual(self.user_state(actual),self.user_state(expected if committed else self.original))

    def test_bitmap_bit_range_undo_ownership(self):
        for overlap,repeat in ((False,False),(False,True),(True,False)):
            with self.subTest(overlap=overlap,repeat=repeat):
                source,before=bitmap_losers(self.original,overlap=overlap,repeat=repeat)
                image=self.prepare(source);status=self.execute(image,'recover')
                if overlap:
                    self.assertEqual(status['open'],-95,status)
                    self.assertEqual((status['writes'],status['flushes']),(0,0))
                    self.assertEqual(image.read_bytes(),source)
                else:
                    self.assertEqual(status['open'],0,status)
                    data=image.read_bytes();_,rec=record(data,6)
                    attr=next(a for _,a in attributes(rec) if int.from_bytes(a[:4],'little')==0x80)
                    self.assertEqual(stream(data,attr),before)

    def test_missing_filename_index_update_is_refused_before_writes(self):
        source=missing_directory_update(self.windows_base)
        image=self.prepare(source);status=self.execute(image,'recover')
        self.assertNotEqual(status['open'],0,status)
        self.assertEqual((status['writes'],status['flushes']),(0,0))
        self.assertEqual(image.read_bytes(),source)

    def user_state(self, data):
        image=self.work/'independent-tree.img';image.write_bytes(data)
        result=[]
        def visit(number,path):
            for reference,value in index_keys(data,number):
                number=reference & 0xffffffffffff
                if number<16:continue
                name=path+'/'+value[66:].decode('utf-16-le')
                _,child=record(data,number)
                directory=bool(int.from_bytes(child[22:24],'little') & 2)
                result.append((name,None if directory else self.cat(image,name).stdout))
                if directory:visit(number,name)
        visit(5,'')
        return sorted(result)

    def mft(self, data):
        _,mft=record(data,0)
        a={int.from_bytes(a[:4],'little'):a for _,a in attributes(mft)}
        mapping=a[0x80];bitmap=stream(data,a[0xb0])
        size,initialized=struct.unpack_from('<QQ',mapping,48)
        allocated=struct.unpack_from('<Q',mapping,40)[0]
        free=[i for i in range(24,initialized//1024) if not bitmap[i//8] & (1 << (i%8))]
        return size,initialized,allocated,bitmap,free

    def check_mft(self, data):
        size,initialized,allocated,bitmap,free=self.mft(data)
        self.assertEqual(size,initialized)
        for i in range(initialized//1024):
            _,f=record(data,i)
            self.assertEqual(bool(int.from_bytes(f[22:24],'little') & 1),bool(bitmap[i//8] & (1 << (i%8))),i)
        mft=struct.unpack_from('<Q',data,48)[0]*4096
        mirror=struct.unpack_from('<Q',data,56)[0]*4096
        self.assertEqual(data[mft:mft+4096],data[mirror:mirror+4096])

    def test_mft_spare_capacity_physical_growth_and_fault_boundaries(self):
        image=self.prepare();size,initialized,allocated,bitmap,free=self.mft(self.original)
        # One directory plus N files exhaust every initialized free user slot.
        n=next(n for n in range(1,200) if n+(n+59)//60==len(free))
        self.assertEqual(self.execute(image,'fill:'+str(n))['result'],0)
        self.assertEqual(self.mft(image.read_bytes())[4],[])
        self.assertEqual(self.execute(image,'create:spare.txt')['result'],0)
        grown=self.mft(image.read_bytes())
        self.assertGreater(grown[1],initialized)
        self.assertEqual(grown[2],allocated) # Initialize existing allocated space first.
        counter=0
        while True:
            state=self.mft(image.read_bytes())
            if not state[4] and state[1]==state[2]:break
            self.assertEqual(self.execute(image,'create:reserve-'+str(counter))['result'],0)
            counter+=1;self.assertLess(counter,20)
        before=image.read_bytes();status=self.execute(image,'matrix','create')
        self.assertGreater(status['cases'],300,status)
        self.assertGreater(status['recovery_cases'],20,status)
        self.assertEqual(image.read_bytes(),before) # Matrix operates only on memory clones.
        self.assertEqual(self.execute(image,'create')['result'],0)
        grown=image.read_bytes();self.check_mft(grown)
        self.assertEqual(self.mft(grown)[2],allocated+4096)
        self.assertEqual(self.cat(image,'/new.txt').returncode,0)

    def test_mft_bitmap_growth_crosses_128_records_in_both_forms(self):
        for resident in (False,True):
            with self.subTest(resident=resident):
                source=resident_mft_bitmap(self.original) if resident else self.original
                image=self.prepare(source)
                used=sum(bool(self.mft(source)[3][i//8] & (1 << (i%8))) for i in range(24,self.mft(source)[1]//1024))
                needed=128-24-used
                n=next(n for n in range(1,150) if n+(n+59)//60==needed)
                self.assertEqual(self.execute(image,'fill:'+str(n))['result'],0)
                state=self.mft(image.read_bytes())
                self.assertEqual((state[1],len(state[3]),state[4]),(128*1024,16,[]))
                if resident:
                    status=self.execute(image,'matrix','create')
                    self.assertGreater(status['recovery_cases'],20,status)
                self.assertEqual(self.execute(image,'create')['result'],0)
                grown=image.read_bytes();self.check_mft(grown)
                state=self.mft(grown)
                self.assertEqual((state[1],len(state[3])),(132*1024,24))
                self.assertEqual(self.cat(image,'/new.txt').returncode,0)

    def test_resident_mft_bitmap_converts_when_record_is_full(self):
        from ntfs_fixture import resident,nonresident
        image=self.prepare();free=self.mft(self.original)[4]
        n=next(n for n in range(1,200) if n+(n+59)//60==len(free))
        self.assertEqual(self.execute(image,'fill:'+str(n))['result'],0)
        i=0
        while True:
            state=self.mft(image.read_bytes())
            if not state[4] and state[1]==state[2]:break
            self.assertEqual(self.execute(image,'create:reserve-'+str(i))['result'],0);i+=1
        data=bytearray(image.read_bytes());physical,mft=record(data,0)
        attrs=[a for _,a in attributes(mft)];old=next(a for a in attrs if int.from_bytes(a[:4],'little')==0x80)
        mapping=list(runs(old));self.assertEqual(len(mapping),1)
        _,lcn,count=mapping[0];self.assertLess(max(lcn,count),128)
        # Two contiguous extents leave exactly one byte of mapping-pair padding.
        pairs=bytes((0x11,count//2,lcn,0x11,count-count//2,count//2,0))
        replacement=nonresident(pairs,state[0],allocated=state[2],highest=count-1,
                                instance=int.from_bytes(old[14:16],'little'))
        bm=next(a for a in attrs if int.from_bytes(a[:4],'little')==0xb0)
        bits=stream(data,bm);resident_bitmap=resident(0xb0,bits+bytes(512-len(bits)),
                                                  instance=int.from_bytes(bm[14:16],'little'))
        attrs=[replacement if a is old else resident_bitmap if a is bm else a for a in attrs]
        start=int.from_bytes(mft[20:22],'little')
        room=1024-start-sum(map(len,attrs))-8
        padding=resident(0x80,bytes(room-40),'padding',instance=20)
        self.assertEqual(len(padding),room)
        attrs.insert(next(i for i,a in enumerate(attrs) if int.from_bytes(a[:4],'little')==0xb0),padding)
        rebuilt=mft[:start]+b''.join(attrs)+b'\xff'*4+bytes(4)
        struct.pack_into('<I',rebuilt,24,1024);struct.pack_into('<H',rebuilt,40,21)
        data[physical:physical+1024]=pack(rebuilt)
        mirror=int.from_bytes(data[56:64],'little')*4096;data[mirror:mirror+1024]=data[physical:physical+1024]
        # Reserve the immediately adjacent cluster so the append needs a new run.
        _,r=record(data,6);a=next(a for _,a in attributes(r) if int.from_bytes(a[:4],'little')==0x80)
        bit=lcn+count;byte=bit//8
        for vcn,where,count in runs(a):
            if vcn*4096<=byte<(vcn+count)*4096:data[where*4096+byte-vcn*4096]|=1 << (bit%8);break
        image=self.prepare(data);status=self.execute(image,'matrix','create')
        self.assertGreater(status['recovery_cases'],20,status)
        self.assertEqual(self.execute(image,'create')['result'],0)
        data=image.read_bytes();self.check_mft(data);_,mft=record(data,0)
        bm=next(a for _,a in attributes(mft) if int.from_bytes(a[:4],'little')==0xb0)
        self.assertEqual(bm[8],1)
        self.assertEqual(len(stream(data,bm)),512)
        self.assertEqual(self.cat(image,'/new.txt').returncode,0)


if __name__=='__main__': unittest.main()
