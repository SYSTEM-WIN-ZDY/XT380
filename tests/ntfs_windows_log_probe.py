#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build a minimal diagnostic WAL on an immutable, owned Windows seed copy.

This original format probe is not the production journal emitter or acceptance.
It uses observed record fields, not Windows implementation code. No Microsoft
media or captured filesystem image is included in the repository.
"""
import argparse
import hashlib
import json
from pathlib import Path
import stat
import struct

from ntfs_metadata_fixture import attributes, index_keys, pack, record, runs, stream, unpack
from ntfs_windows_image import partition, replace
from ntfs_windows_log_fixture import Log, _restart_table


def digest(path):
    result=hashlib.sha256()
    with path.open('rb') as source:
        while data:=source.read(1024*1024):result.update(data)
    return result.hexdigest()


def probe(image, filename='resident.txt', *, whole_file=False, commit=False, no_tables=False, observed_open=False,
          empty_data_flags=False):
    image=bytearray(image)
    assert image[3:11]==b'NTFS    ' and int.from_bytes(image[11:13],'little')==512
    assert image[13]==8 and image[64]==246, 'probe requires 512/4096/1024 geometry'
    _,mft=record(image,0);reference=int.from_bytes(mft[16:18],'little')<<48
    number=next(ref&0xffffffffffff for ref,value in index_keys(image)
                if value[66:].decode('utf-16-le')==filename)
    physical,child=record(image,number)
    roff,value=next((at,a) for at,a in attributes(child) if int.from_bytes(a[:4],'little')==0x80 and not a[9])
    assert not value[8], 'minimal probe uses a resident stream'
    original=stream(image,value);assert len(original)>=4
    aoff=int.from_bytes(value[20:22],'little')+1
    _,log_record=record(image,2)
    log_attr=next(a for _,a in attributes(log_record) if int.from_bytes(a[:4],'little')==0x80 and not a[9])
    log=Log(len(stream(image,log_attr)),1,client_sequence=0,restart_area=48,client_array=64)
    log.sequence=max(log.sequence,(int.from_bytes(child[8:16],'little')>>(64-log.bits))+1)

    def operation(code, undo=0, redo=b'', old=b'', *, lcns=(), vcn=0, within=0, roff=0, aoff=0, undo_next=None):
        at=max(40,32+len(lcns)*8);back=(at+len(redo)+7)&~7
        data=bytearray((back+len(old)+7)&~7)
        struct.pack_into('<8H',data,0,code,undo,at,len(redo),back,len(old),24,len(lcns))
        struct.pack_into('<3H',data,16,roff,aoff,within//512);struct.pack_into('<Q',data,24,vcn)
        if lcns:
            for n,lcn in enumerate(lcns):struct.pack_into('<Q',data,32+8*n,lcn)
        else:struct.pack_into('<Q',data,32,0xffffffffffffffff)
        # Observed field +22 is two in these 1 KiB FILE/control records.
        # The approved reader does not assign it a broader format meaning.
        if code in (2,7,26,27,29,31):struct.pack_into('<H',data,22,2)
        if code==28 and observed_open:struct.pack_into('<H',data,22,2)
        data[at:at+len(redo)]=redo;data[back:back+len(old)]=old
        flags=4 if code in (29,31) else 2 if code==27 else 0
        if empty_data_flags:
            if not redo:flags|=2
            if not old and undo!=1:flags|=4
        return log.append(data,tx=24,undo_next=undo_next,flags=flags)

    first=log.lsn()
    if no_tables:
        cp=bytearray(112);struct.pack_into('<I',cp,0,1);struct.pack_into('<Q',cp,8,first)
        struct.pack_into('<I',cp,80,4096);struct.pack_into('<Q',cp,104,first)
        restart=log.append(cp,kind=2)
    opened=bytearray(40)
    struct.pack_into('<III',opened,0,0xffffffff,0,0x80)
    opened_lsn=(log.records[-1][0] if log.records else 0) if observed_open else log.lsn()
    struct.pack_into('<QQ',opened,16,reference,opened_lsn)
    operation(28,redo=opened)
    expected=original[:1]+b'WIN'+original[4:]
    if whole_file:
        after=bytearray(child);after[roff+aoff:roff+aoff+3]=b'WIN'
        struct.pack_into('<Q',after,8,log.lsn())
        update=operation(2,2,after,child,lcns=[physical//4096],vcn=number//4,within=physical%4096)
    else:
        update=operation(7,7,b'WIN',original[1:4],lcns=[physical//4096],vcn=number//4,
                         within=physical%4096,roff=roff,aoff=aoff)
    if commit:operation(26,1,undo_next=0)
    operation(27,1,undo_next=0);log.previous.pop(24,None)
    if not no_tables:
        oat=_restart_table(40,[opened]);struct.pack_into('<I',oat,12,0xffffffff)
        checkpoint=operation(29,redo=oat)
        dirty=bytearray(40)
        struct.pack_into('<IIIIQQQ',dirty,0,0xffffffff,24,4096,1,number//4,update,physical//4096)
        dpt=_restart_table(40,[dirty]);struct.pack_into('<I',dpt,12,0xffffffff)
        dirty_lsn=operation(31,redo=dpt);operation(27,1,undo_next=0)
        cp=bytearray(112);struct.pack_into('<I',cp,0,1)
        struct.pack_into('<QQ',cp,8,checkpoint,checkpoint);struct.pack_into('<Q',cp,32,dirty_lsn)
        struct.pack_into('<I',cp,48,len(oat));struct.pack_into('<I',cp,56,len(dpt))
        struct.pack_into('<I',cp,80,4096);struct.pack_into('<Q',cp,104,checkpoint)
        restart=log.append(cp,kind=2)
    raw=log.image(restart,first)
    assert len(log.pages)==1, 'minimal diagnostic must fit one log page'
    number=next(iter(log.pages));page=unpack(raw[number*4096:(number+1)*4096])
    struct.pack_into('<H',page,24,log.at);raw[number*4096:(number+1)*4096]=pack(page)
    struct.pack_into('<Q',page,8,number*4096)
    for tail in (2,3):raw[tail*4096:(tail+1)*4096]=pack(page)
    for at in (0,4096):
        page=unpack(raw[at:at+4096]);struct.pack_into('<I',page,48+32,log.records[-1][2])
        raw[at:at+4096]=pack(page)
    for vcn,lcn,count in runs(log_attr):image[lcn*4096:(lcn+count)*4096]=raw[vcn*4096:(vcn+count)*4096]
    return image,expected


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--seed-case',type=Path,required=True)
    parser.add_argument('--work',type=Path,required=True,help='new owned output directory')
    parser.add_argument('--whole-file',action='store_true')
    parser.add_argument('--commit',action='store_true',help='isolate a separate COMMIT before terminal FORGET')
    parser.add_argument('--no-tables',action='store_true',help='analyze updates after an empty checkpoint')
    parser.add_argument('--observed-open',action='store_true',help='use observed MST hint and preceding global LSN')
    parser.add_argument('--empty-data-flags',action='store_true',help='mark absent zero redo/undo buffers')
    args=parser.parse_args();seed=args.seed_case.resolve(strict=True)
    evidence=json.loads((seed/'result.json').read_text());source=json.loads((seed/'input.json').read_text())
    assert source['phase']=='seed' and evidence['passed'], 'successful owned Windows seed required'
    disk=seed/'disk.img';volume=seed/'windows-volume.img'
    for path in (disk,volume):
        assert not path.is_symlink() and stat.S_ISREG(path.stat().st_mode), 'regular source images required'
    _,length=partition(disk);assert volume.stat().st_size==length
    before={str(path):digest(path) for path in (disk,volume)}
    image,expected=probe(volume.read_bytes(),whole_file=args.whole_file,commit=args.commit,no_tables=args.no_tables,
                         observed_open=args.observed_open,empty_data_flags=args.empty_data_flags)
    work=args.work.resolve();work.mkdir()
    with (work/'volume.img').open('xb') as out:out.write(image)
    replace(disk,work/'volume.img',work/'disk.img')
    assert before=={str(path):digest(path) for path in (disk,volume)}, 'source images changed'
    report={'diagnostic_only':True,'acceptance':False,'nonce':source['nonce'],'whole_file':args.whole_file,
            'separate_commit':args.commit,'no_tables':args.no_tables,'observed_open':args.observed_open,
            'empty_data_flags':args.empty_data_flags,
            'expected_path':'resident.txt',
            'expected_sha256':hashlib.sha256(expected).hexdigest(),'sources_unchanged':before}
    (work/'probe.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(report,indent=2))


if __name__=='__main__':main()
