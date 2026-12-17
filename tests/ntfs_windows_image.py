# SPDX-License-Identifier: Apache-2.0
"""Original bounds/CRC checks for disposable Windows acceptance disk copies."""
import binascii
import errno
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import time
import uuid

BASIC_DATA=uuid.UUID('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7').bytes_le


def copy_exact(source,destination,length):
    """Bounded, offset-based transfer; retry transient DrvFS allocation errors.

    Explicit offsets make a retried write idempotent even when the transport
    failed after Windows accepted bytes. Partial writes are advanced precisely.
    """
    read_at,write_at=source.tell(),destination.tell()
    while length:
        amount=min(65536,length)
        for attempt in range(6):
            try:
                block=os.pread(source.fileno(),amount,read_at)
                break
            except OSError as error:
                if error.errno!=errno.ENOMEM or attempt==5:raise
                amount=min(amount,4096);time.sleep(.05)
        if not block:raise OSError(errno.EIO,'short source image')
        done=0;limit=len(block)
        while done<len(block):
            for attempt in range(6):
                try:
                    count=os.pwrite(destination.fileno(),block[done:done+limit],write_at+done)
                    break
                except OSError as error:
                    if error.errno!=errno.ENOMEM or attempt==5:raise
                    limit=min(limit,4096);time.sleep(.05)
            if not count:raise OSError(errno.EIO,'short destination image write')
            done+=count
        read_at+=len(block);write_at+=len(block);length-=len(block)
    source.seek(read_at);destination.seek(write_at)


def partition(image,sector=512):
    assert image.is_file(),'only regular image files are accepted'
    size=image.stat().st_size
    assert size%sector==0
    with image.open('rb') as source:
        source.seek(sector);header=source.read(sector)
        assert header[:8]==b'EFI PART' and struct.unpack_from('<I',header,12)[0]==92
        checksum=struct.unpack_from('<I',header,16)[0]
        copy=bytearray(header[:92]);copy[16:20]=bytes(4)
        assert binascii.crc32(copy)==checksum,'primary GPT CRC'
        here,alternate,first,last=struct.unpack_from('<QQQQ',header,24)
        assert here==1 and alternate==size//sector-1 and first<=last<alternate
        table_at,count,entry_size,table_crc=struct.unpack_from('<QIII',header,72)
        assert 0<count<=128 and entry_size==128 and table_at>=2
        source.seek(table_at*sector);table=source.read(count*entry_size)
        assert len(table)==count*entry_size and binascii.crc32(table)==table_crc,'GPT entries CRC'
        source.seek(alternate*sector);backup=source.read(sector)
        assert backup[:8]==b'EFI PART'
        copy=bytearray(backup[:92]);expected=struct.unpack_from('<I',copy,16)[0];copy[16:20]=bytes(4)
        assert binascii.crc32(copy)==expected,'backup GPT CRC'
        assert struct.unpack_from('<QQ',backup,24)==(alternate,1) and backup[40:72]==header[40:72]
        backup_at=struct.unpack_from('<Q',backup,72)[0]
        assert backup_at<alternate and struct.unpack_from('<III',backup,80)==(count,entry_size,table_crc)
        source.seek(backup_at*sector);assert source.read(len(table))==table,'backup GPT entries'
        ranges=[];result=[]
        for at in range(0,len(table),entry_size):
            entry=table[at:at+entry_size]
            if entry[:16]==bytes(16):continue
            begin,end=struct.unpack_from('<QQ',entry,32)
            assert first<=begin<=end<=last
            assert all(end<a or b<begin for a,b in ranges),'overlapping partitions'
            ranges.append((begin,end))
            if entry[:16]==BASIC_DATA:result.append((begin*sector,(end-begin+1)*sector))
        assert len(result)==1,'one owned NTFS data partition is required'
        offset,length=result[0];source.seek(offset);boot=source.read(512)
        assert boot[3:11]==b'NTFS    ' and boot[510:512]==b'\x55\xaa'
        assert struct.unpack_from('<H',boot,11)[0]==sector,'NTFS/backend sector mismatch'
        assert struct.unpack_from('<Q',boot,40)[0]<=length//sector,'NTFS length outside partition'
        return offset,length


def extract(image,output,sector=512):
    offset,length=partition(image,sector)
    with image.open('rb') as source, output.open('xb') as destination:
        source.seek(offset);copy_exact(source,destination,length)
    return offset,length


def replace(image,volume,output,sector=512):
    offset,length=partition(image,sector)
    assert volume.stat().st_size==length
    with image.open('rb') as source,output.open('xb') as destination:
        copy_exact(source,destination,image.stat().st_size)
    with output.open('r+b') as destination, volume.open('rb') as source:
        destination.seek(offset);copy_exact(source,destination,length)
    assert partition(output,sector)==(offset,length)


def native_manifest(harness,reader,image):
    completed=subprocess.run([str(harness),str(image),'manifest'],capture_output=True,text=True)
    assert completed.returncode==0,completed.stdout+completed.stderr
    events=[json.loads(line) for line in completed.stdout.splitlines()]
    assert events[-1]['event']=='result' and events[-1]['result']==0
    result={}
    for entry in events:
        if entry.get('event')!='entry':continue
        name=entry['path'];assert name not in result
        value={'directory':entry['directory']}
        if not value['directory']:
            data=subprocess.check_output([str(reader),str(image),'read','/'+name])
            assert len(data)==entry['size']
            value.update(size=len(data),sha256=hashlib.sha256(data).hexdigest())
        result[name]=value
    return result


def windows_manifest(report):
    result={}
    assert report['passed']
    for entry in report['events']:
        if entry.get('event')!='entry':continue
        name=entry['path'];assert name not in result
        result[name]={key:entry[key] for key in ('directory','size','sha256') if key in entry}
    return result
