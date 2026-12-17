# SPDX-License-Identifier: Apache-2.0
"""ATTRIBUTE_LIST MFT growth and 4Kn transactions, including all crash cuts."""
import json
import struct
import subprocess
import unittest
import test_ntfs_metadata as metadata
from ntfs_metadata_fixture import (record,record_size,attributes,stream,runs,mft_mapping,
                                   attribute_fragments,assembled,pack,unpack,legacy_sequence_width)
from ntfs_mft_fixture import attribute_list_mft
from ntfs_windows_log_fixture import windows_log


class NtfsMft4KnTests(unittest.TestCase):
    prepare=metadata.NtfsMetadataTests.prepare
    execute=metadata.NtfsMetadataTests.execute
    cat=metadata.NtfsMetadataTests.cat

    @classmethod
    def setUpClass(cls):
        metadata.NtfsMetadataTests.setUpClass.__func__(cls)
        cls.bases={512:cls.original}
        image=cls.work/'4kn-base.img'
        with image.open('wb') as f:f.truncate(16*1024*1024)
        subprocess.run(['mkntfs','-F','-Q','-s','4096','-c','4096',str(image)],check=True,capture_output=True)
        source=cls.work/'data';source.write_bytes(cls.data)
        subprocess.run(['ntfscp',str(image),str(source),'/data.bin'],check=True,capture_output=True)
        cls.bases[4096]=image.read_bytes()

    @classmethod
    def tearDownClass(cls):cls.temporary.cleanup()

    def mft(self,data):
        size,root,first,mapping=mft_mapping(data)
        bitmap=assembled(data,attribute_fragments(data,0,0xb0))
        initialized=int.from_bytes(first[56:64],'little');allocated=int.from_bytes(first[40:48],'little')
        free=[n for n in range(24,initialized//size) if not bitmap[n//8] & (1 << (n%8))]
        return size,initialized,allocated,bitmap,free

    def verify(self,data):
        size,initialized,allocated,bitmap,free=self.mft(data)
        mft=int.from_bytes(data[48:56],'little')*4096;mirror=int.from_bytes(data[56:64],'little')*4096
        self.assertEqual(data[mft:mft+size*4],data[mirror:mirror+size*4])
        for n in range(initialized//size):
            _,r=record(data,n)
            self.assertEqual(bool(int.from_bytes(r[22:24],'little') & 1),bool(bitmap[n//8] & (1 << (n%8))),n)

    def exhaust(self,image, *, keep_one=False):
        count=len(self.mft(image.read_bytes())[4])-(1 if keep_one else 0)
        n=next(n for n in range(1,150) if n+(n+59)//60==count)
        status=self.execute(image,'fill:'+str(n));self.assertEqual(status.get('result'),0,status)
        index=0
        while True:
            state=self.mft(image.read_bytes())
            if state[1]==state[2] and len(state[4])==int(keep_one):return
            self.assertEqual(self.execute(image,'create:reserve-'+str(index))['result'],0)
            index+=1;self.assertLess(index,30)

    def test_attribute_list_forms_and_extension_bitmap_updates(self):
        for sector in (512,4096):
            for nonres,bmp in ((False,True),(True,False)):
                with self.subTest(sector=sector,list_nonresident=nonres,bitmap_resident=bmp):
                    source=attribute_list_mft(self.bases[sector],nonresident_list=nonres,
                                              bitmap_resident=bmp,full_extensions=True,full_base=nonres)
                    image=self.prepare(source)
                    self.assertEqual(self.cat(image,'/data.bin').stdout,self.data)
                    self.assertEqual(self.execute(image,'fill:65')['result'],0)
                    self.verify(image.read_bytes())
                    self.assertGreater(self.mft(image.read_bytes())[1],self.mft(source)[1])
                    self.assertEqual(self.cat(image,'/bucket-1/entry-064').returncode,0)
                    self.assertEqual(self.cat(image,'/data.bin').stdout,self.data)
                    self.assertEqual(self.execute(image,'recover')['writes'],0)

    def test_mft_growth_extension_relocation_and_every_failure_boundary(self):
        for sector in (512,4096):
            with self.subTest(sector=sector):
                source=attribute_list_mft(self.bases[sector],nonresident_list=True,bitmap_resident=True,
                                          full_extensions=True,full_base=True)
                image=self.prepare(source);self.exhaust(image)
                before=image.read_bytes();status=self.execute(image,'matrix','create')
                self.assertGreater(status['cases'],300,status)
                self.assertGreater(status['recovery_cases'],0,status)
                self.assertEqual(image.read_bytes(),before)
                self.assertEqual(self.execute(image,'create')['result'],0)
                self.verify(image.read_bytes())
                self.assertGreater(self.mft(image.read_bytes())[2],self.mft(before)[2])
                self.assertEqual(self.cat(image,'/new.txt').returncode,0)

    def test_new_data_extent_and_resident_list_conversion_without_reserved_slots(self):
        for sector in (512,4096):
            with self.subTest(sector=sector):
                source=attribute_list_mft(self.bases[sector],bitmap_resident=True,full_extensions=True,
                                          full_base=True,reserve_metadata=True)
                image=self.prepare(source);self.exhaust(image,keep_one=True)
                before=image.read_bytes();parts=attribute_fragments(before,0,0x80)
                self.assertEqual(len(parts),2)
                status=self.execute(image,'matrix','create')
                self.assertGreater(status['recovery_cases'],0,status)
                self.assertEqual(self.execute(image,'create')['result'],0)
                result=image.read_bytes();self.verify(result)
                self.assertEqual(len(attribute_fragments(result,0,0x80)),3)
                _,base=record(result,0);al=next(a for _,a in attributes(base) if int.from_bytes(a[:4],'little')==0x20)
                self.assertEqual(al[8],1)
                self.assertEqual(self.cat(image,'/new.txt').returncode,0)

    def test_4kn_namespace_data_and_repeated_crash_recovery(self):
        for operation in ('create','mkdir','unlink','rename','grow','shrink','pwrite'):
            with self.subTest(operation=operation):
                image=self.prepare(self.bases[4096]);status=self.execute(image,'matrix',operation)
                self.assertGreater(status['cases'],300,status)
                self.assertGreater(status['recovery_cases'],0,status)

    def test_4kn_foreign_redo_undo_and_recovery_recuts(self):
        image=self.prepare(self.bases[4096]);source=self.work/'small';source.write_bytes(b'0123456789abcdef')
        subprocess.run(['ntfscp',str(image),str(source),'/small.txt'],check=True,capture_output=True)
        base=image.read_bytes()
        for version,outcome in ((1,'committed'),(2,'active'),(2,'clr')):
            with self.subTest(version=version,outcome=outcome):
                dirty,expected=windows_log(base,version=version,outcome=outcome,tables=True,wrap=True,tail=True)
                image=self.prepare(dirty)
                if outcome!='clr':
                    status=self.execute(image,'recover-matrix')
                    self.assertGreater(status['recovery_cases'],300,status)
                self.assertEqual(self.execute(image,'recover')['open'],0)
                self.assertEqual(self.cat(image,'/small.txt').stdout,expected)
                self.assertEqual(self.execute(image,'recover')['writes'],0)

    def test_legacy_sequence_width_migrates_with_repeatable_recovery(self):
        image=self.prepare(self.bases[4096])
        self.assertEqual(self.execute(image,'create')['result'],0)
        source=legacy_sequence_width(image.read_bytes());image=self.prepare(source)
        status=self.execute(image,'matrix','create:canonical.txt')
        self.assertGreater(status['cases'],300,status)
        self.assertGreater(status['recovery_cases'],0,status)
        self.assertEqual(self.execute(image,'create:canonical.txt')['result'],0)
        data=image.read_bytes();_,rec=record(data,2)
        a=next(a for _,a in attributes(rec) if int.from_bytes(a[:4],'little')==0x80)
        raw=stream(data,a);restart=unpack(raw[:4096]);ra=int.from_bytes(restart[24:26],'little')
        self.assertEqual(int.from_bytes(restart[ra+16:ra+20],'little'),67-len(raw).bit_length())
        self.assertEqual(self.cat(image,'/canonical.txt').returncode,0)

    def test_backend_geometry_mismatch_never_writes(self):
        for sector,actual in ((512,4096),(4096,512)):
            image=self.prepare(self.bases[sector]);before=image.read_bytes()
            status=self.execute(image,'create','geometry:'+str(actual))
            self.assertEqual(status['open'],-22,status)
            self.assertEqual((status['writes'],status['flushes']),(0,0))
            self.assertEqual(image.read_bytes(),before)

    def test_stale_attribute_list_reference_is_refused_without_writes(self):
        for sector in (512,4096):
            source=attribute_list_mft(self.bases[sector]);source=bytearray(source)
            physical,base=record(source,0);at,al=next((at,a) for at,a in attributes(base) if int.from_bytes(a[:4],'little')==0x20)
            value=int.from_bytes(al[20:22],'little');size=int.from_bytes(al[16:20],'little')
            for n in range(0,size,32):
                if int.from_bytes(al[value+n:value+n+4],'little')==0x80 and int.from_bytes(al[value+n+8:value+n+16],'little'):
                    base[at+value+n+22]^=1;break
            source[physical:physical+len(base)]=pack(base)
            mirror=int.from_bytes(source[56:64],'little')*4096;source[mirror:mirror+len(base)]=source[physical:physical+len(base)]
            image=self.prepare(source);status=self.execute(image,'create')
            self.assertNotEqual(status['open'],0,status)
            self.assertEqual((status['writes'],status['flushes']),(0,0))
            self.assertEqual(image.read_bytes(),source)


if __name__=='__main__':unittest.main()
