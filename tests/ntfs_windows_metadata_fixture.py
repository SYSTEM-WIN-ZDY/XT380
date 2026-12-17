# SPDX-License-Identifier: Apache-2.0
"""Original passive-root and forbidden utility-update format fixtures."""
import struct
from ntfs_fixture import resident
from ntfs_metadata_fixture import record,record_size,attributes,stream,runs,pack
from ntfs_windows_log_fixture import Log


def root_initializer(image,nonempty=False):
    image=bytearray(image);at,root=record(image,5);size=record_size(image)
    values=[a for _,a in attributes(root)]
    instance=max(int.from_bytes(a[14:16],'little') for a in values)+1
    value=bytearray(56)
    struct.pack_into('<QQ',value,0,5 | (int.from_bytes(root[16:18],'little') << 48),0x87543210)
    struct.pack_into('<Q',value,48,2)
    if nonempty:value[24]=1
    values.append(resident(0x100,value,'$TXF_DATA',instance=instance))
    values.sort(key=lambda a:int.from_bytes(a[:4],'little'))
    start=int.from_bytes(root[20:22],'little');rebuilt=root[:start]+b''.join(values)+b'\xff'*4+bytes(4)
    assert len(rebuilt)<=size
    struct.pack_into('<I',rebuilt,24,len(rebuilt));struct.pack_into('<H',rebuilt,40,instance+1)
    rebuilt+=bytes(size-len(rebuilt));image[at:at+size]=pack(rebuilt)
    return image


def forbidden_utility_update(image):
    image=bytearray(image);where,root=record(image,5)
    at,utility=next((at,a) for at,a in attributes(root) if int.from_bytes(a[:4],'little')==0x100)
    _,mft=record(image,0);reference=int.from_bytes(mft[16:18],'little') << 48
    _,metadata=record(image,2);attr=next(a for _,a in attributes(metadata) if int.from_bytes(a[:4],'little')==0x80)
    log=Log(len(stream(image,attr)),client_sequence=0,restart_area=48,client_array=64)
    start=log.lsn();checkpoint=bytearray(112);struct.pack_into('<I',checkpoint,0,1)
    struct.pack_into('<Q',checkpoint,8,start);struct.pack_into('<I',checkpoint,80,4096)
    log.append(checkpoint,kind=2)
    opened=bytearray(40);struct.pack_into('<I',opened,0,0xffffffff);struct.pack_into('<I',opened,8,0x80)
    struct.pack_into('<Q',opened,16,reference);log.operation(0x1c,0,opened)
    log.operation(7,7,b'\x01',b'\x00',vcn=5//(4096//record_size(image)),lcns=[where//4096],
                  start=where%4096,roff=at,aoff=int.from_bytes(utility[20:22],'little')+24)
    log.operation(0x1a);log.operation(0x1b)
    raw=log.image(start,start)
    for vcn,lcn,count in runs(attr):image[lcn*4096:(lcn+count)*4096]=raw[vcn*4096:(vcn+count)*4096]
    return image
