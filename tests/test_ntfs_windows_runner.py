# SPDX-License-Identifier: Apache-2.0
"""Acceptance evidence must reject torn, stale and misplaced control records."""
import binascii
import errno
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch
import uuid
from run_ntfs_windows import (blank_gpt,control_events,extract_trace,DISK_BYTES,CONTROL_START,CONTROL_LIMIT,CONTROL_RECORD)
from ntfs_windows_image import copy_exact, partition


class WindowsEvidenceTests(unittest.TestCase):
    def test_image_transfer_retries_oom_and_short_writes_without_changing_sources(self):
        with tempfile.TemporaryDirectory() as directory:
            source=Path(directory)/'source';target=Path(directory)/'target'
            data=bytes(n%251 for n in range(90000));source.write_bytes(b'prefix'+data+b'suffix')
            read,write=os.pread,os.pwrite;reads=writes=0
            def flaky_read(fd,size,at):
                nonlocal reads
                reads+=1
                if reads==1:raise OSError(errno.ENOMEM,'transport allocation')
                return read(fd,size,at)
            def flaky_write(fd,block,at):
                nonlocal writes
                writes+=1
                if writes==1:raise OSError(errno.ENOMEM,'transport allocation')
                return write(fd,block[:127],at)
            with source.open('rb') as original,target.open('xb') as destination:
                original.seek(6);destination.write(b'head');destination.flush()
                with patch('ntfs_windows_image.os.pread',flaky_read),patch('ntfs_windows_image.os.pwrite',flaky_write):
                    copy_exact(original,destination,len(data))
                self.assertEqual(original.tell(),6+len(data))
            self.assertEqual(target.read_bytes(),b'head'+data)
            self.assertEqual(source.read_bytes(),b'prefix'+data+b'suffix')

    def test_entry_batches_preserve_complete_record_sequence(self):
        with tempfile.TemporaryDirectory() as directory:
            image=Path(directory)/'owned.img';nonce=str(uuid.uuid4())
            with image.open('xb') as output:output.truncate(DISK_BYTES)
            entries=[{'event':'entry','path':str(n),'directory':False,'size':0,'sha256':'0'*64} for n in range(20)]
            def save(slot,sequence,value):
                body=json.dumps(value).encode();record=bytearray(CONTROL_RECORD)
                record[:8]=b'XJWINLOG';struct.pack_into('<QII',record,8,sequence,len(body),binascii.crc32(body))
                record[24:60]=nonce.encode();record[64:64+len(body)]=body
                with image.open('r+b') as output:
                    output.seek(CONTROL_START+slot*CONTROL_RECORD);output.write(record)
            save(0,1,entries);save(1,2,{'event':'agent-pass'})
            self.assertEqual(control_events(image,nonce,complete=True),entries+[{'event':'agent-pass'}])
            save(0,1,[{'event':'agent-pass'}])
            with self.assertRaisesRegex(ValueError,'gaps or wrapped'):control_events(image,nonce,complete=True)

    def test_trace_export_requires_bounded_length_matching_nonce_and_crc(self):
        with tempfile.TemporaryDirectory() as directory:
            work=Path(directory);disk=work/'disk.img';nonce=str(uuid.uuid4());data=b'private diagnostic fixture'
            with disk.open('xb') as output:output.truncate(DISK_BYTES)
            header=bytearray(512);header[:8]=b'XJNTRACE';header[16:52]=nonce.encode()
            struct.pack_into('<II',header,8,len(data),binascii.crc32(data))
            def save(value=header,payload=data):
                with disk.open('r+b') as output:
                    output.seek(2*1024*1024);output.write(value);output.write(payload)
            save();self.assertTrue(extract_trace(disk,nonce,work));self.assertEqual((work/'ntfs.etl').read_bytes(),data)
            with self.assertRaisesRegex(AssertionError,'nonce'):extract_trace(disk,str(uuid.uuid4()),work)
            save(payload=b'x'+data[1:])
            with self.assertRaisesRegex(AssertionError,'CRC'):extract_trace(disk,nonce,work)
            oversized=bytearray(header);struct.pack_into('<I',oversized,8,2*1024*1024)
            save(oversized)
            with self.assertRaisesRegex(AssertionError,'bounded'):extract_trace(disk,nonce,work)

    def test_device_and_directory_inputs_are_refused_before_disk_reads(self):
        with tempfile.TemporaryDirectory() as directory:
            for path in (Path('/dev/null'),Path(directory)):
                with self.assertRaisesRegex(AssertionError,'only regular image'):
                    partition(path)

    def test_torn_stale_wrong_nonce_and_wrong_slot_are_not_evidence(self):
        with tempfile.TemporaryDirectory() as directory:
            image=Path(directory)/'owned.img';nonce=str(uuid.uuid4())
            with image.open('xb') as output:output.truncate(DISK_BYTES)
            blank_gpt(image,512,nonce)
            with image.open('rb') as source:original=source.read(CONTROL_START)
            def record(sequence,event,token=nonce):
                data=(json.dumps(event)+'\n').encode();value=bytearray(CONTROL_RECORD)
                value[:8]=b'XJWINLOG';struct.pack_into('<QII',value,8,sequence,len(data),binascii.crc32(data))
                value[24:60]=token.encode();value[64:64+len(data)]=data
                return value
            good=record(1,{'event':'agent-start'})
            stale=record(2,{'event':'agent-pass'},str(uuid.uuid4()))
            torn=record(3,{'event':'chkdsk','code':0});torn[65]^=1
            misplaced=record(9,{'event':'shutdown-request'})
            with image.open('r+b') as output:
                output.seek(CONTROL_START)
                for value in (good,stale,torn,misplaced):output.write(value)
            self.assertEqual(control_events(image,nonce),[{'event':'agent-start'}])
            with image.open('rb') as source:self.assertEqual(source.read(CONTROL_START),original)
            with image.open('r+b') as output:
                output.seek(CONTROL_START+3*CONTROL_RECORD)
                output.write(record(4,{'event':'agent-pass'}))
            with self.assertRaisesRegex(ValueError,'gaps or wrapped'):
                control_events(image,nonce,complete=True)
            slots=(CONTROL_LIMIT-CONTROL_START)//CONTROL_RECORD
            with image.open('r+b') as output:
                output.seek(CONTROL_START);output.write(record(slots+1,{'event':'agent-start'}))
            with self.assertRaisesRegex(ValueError,'gaps or wrapped'):
                control_events(image,nonce,complete=True)

    def test_both_gpt_geometries_reserve_the_evidence_region(self):
        with tempfile.TemporaryDirectory() as directory:
            for sector in (512,4096):
                image=Path(directory)/str(sector)
                with image.open('xb') as output:output.truncate(DISK_BYTES)
                nonce=str(uuid.uuid4());blank_gpt(image,sector,nonce)
                with image.open('rb') as source:
                    source.seek(sector);header=source.read(sector)
                    first=struct.unpack_from('<Q',header,40)[0]
                    self.assertGreaterEqual(first*sector,CONTROL_LIMIT)
                    self.assertEqual(header[56:72],uuid.UUID(nonce).bytes_le)
                    expected=struct.unpack_from('<I',header,16)[0]
                    header=bytearray(header[:92]);header[16:20]=bytes(4)
                    self.assertEqual(binascii.crc32(header),expected)


if __name__=='__main__':unittest.main()
