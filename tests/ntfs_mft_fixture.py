# SPDX-License-Identifier: Apache-2.0
"""Original ATTRIBUTE_LIST fixtures on disposable independently formatted NTFS.

Only public record fields are constructed; no filesystem implementation is used.
"""
import struct
from ntfs_fixture import resident,nonresident
from ntfs_metadata_fixture import (record,record_size,attributes,runs,stream,pack,unpack,
                                   attribute_fragments,assembled,_physical,mft_mapping)


def pairs(mapping):
    result=bytearray();last=0
    for vcn,lcn,count in mapping:
        n=max(1,(count.bit_length()+7)//8);delta=lcn-last;d=1
        while not -(1 << (d*8-1))<=delta<(1 << (d*8-1)):d+=1
        result+=bytes((n|(d<<4),))+count.to_bytes(n,'little')+delta.to_bytes(d,'little',signed=True)
        last=lcn
    return result+b'\0'


def file_record(number,attrs,size,owner,sequence=1):
    p=bytearray(size);p[:4]=b'FILE';start=(48+(size//512+1)*2+7)&~7
    struct.pack_into('<HH',p,4,48,size//512+1);struct.pack_into('<HHHH',p,16,sequence,0,start,1)
    struct.pack_into('<I',p,28,size);struct.pack_into('<Q',p,32,owner);struct.pack_into('<I',p,44,number)
    struct.pack_into('<H',p,40,max((int.from_bytes(a[14:16],'little') for a in attrs),default=0)+1)
    struct.pack_into('<H',p,48,0x31a7)
    at=start
    for a in attrs:p[at:at+len(a)]=a;at+=len(a)
    assert at+8<=size
    struct.pack_into('<I',p,at,0xffffffff);struct.pack_into('<I',p,24,at+8)
    return pack(p)


def list_entry(a,reference):
    names=a[9]*2;value=bytearray((26+names+7)&~7)
    struct.pack_into('<IHBBQQH',value,0,int.from_bytes(a[:4],'little'),len(value),a[9],26 if names else 0,
                     int.from_bytes(a[16:24],'little') if a[8] else 0,reference,int.from_bytes(a[14:16],'little'))
    if names:value[26:26+names]=a[int.from_bytes(a[10:12],'little'):int.from_bytes(a[10:12],'little')+names]
    return value


def attribute_list_mft(image, *, nonresident_list=False, bitmap_resident=False, full_extensions=False, full_base=False, reserve_metadata=False):
    image=bytearray(image);size,root,first,mapping=mft_mapping(image)
    assert len(mapping)==1
    physical=int.from_bytes(image[48:56],'little')*4096
    base_ref=int.from_bytes(root[16:18],'little') << 48
    attrs=[a for _,a in attributes(root)]
    bmp=next(a for a in attrs if int.from_bytes(a[:4],'little')==0xb0)
    bits=bytearray(stream(image,bmp));free=[n for n in range(16,24) if not bits[n//8] & (1 << (n%8))]
    assert len(free)>=2
    tail_number,bitmap_number=free[:2]
    for n in free[:2]:bits[n//8]|=1 << (n%8)
    total=mapping[0][2];split=total//2
    assert tail_number*size<(split*4096) and total-split>=2
    first_map=[(0,mapping[0][1],split)]
    tail_map=[(split,mapping[0][1]+split,(total-split)//2),
              (split+(total-split)//2,mapping[0][1]+split+(total-split)//2,total-split-(total-split)//2)]
    data=nonresident(pairs(first_map),int.from_bytes(first[48:56],'little'),
                     allocated=int.from_bytes(first[40:48],'little'),highest=split-1,
                     instance=int.from_bytes(first[14:16],'little'))
    tail=nonresident(pairs(tail_map),0,allocated=0,lowest=split,highest=total-1,instance=0)
    if bitmap_resident:bmp=resident(0xb0,bits,instance=0)
    else:
        old_bmp=bmp;bmp=bytearray(bmp);struct.pack_into('<H',bmp,14,0)
        for vcn,lcn,count in runs(old_bmp):
            at=vcn*4096;amount=min(len(bits)-at,count*4096)
            if amount>0:image[lcn*4096:lcn*4096+amount]=bits[at:at+amount]
    base=[data if a is first else a for a in attrs if int.from_bytes(a[:4],'little')!=0xb0]
    # first was decoded independently, so replace by type rather than identity.
    base=[data if int.from_bytes(a[:4],'little')==0x80 and not a[9] else a for a in base]
    ext={tail_number:[tail],bitmap_number:[bmp]}
    if full_extensions:
        for n in ext:
            start=(48+(size//512+1)*2+7)&~7
            available=size-start-sum(map(len,ext[n]))-8
            name='pad-'+str(n);header=(24+len(name)*2+7)&~7
            padding=resident(0x80,bytes(available-header),name,instance=1)
            assert len(padding)==available
            ext[n].append(padding)
            ext[n].sort(key=lambda a:(int.from_bytes(a[:4],'little'),a[int.from_bytes(a[10:12],'little'):int.from_bytes(a[10:12],'little')+a[9]*2]))
    if reserve_metadata:
        for k,n in enumerate(free[2:]):
            bits[n//8]|=1 << (n%8)
            start=(48+(size//512+1)*2+7)&~7
            available=size-start-8
            ext[n]=[resident(0x80,bytes(available-32),chr(65+k),instance=0)]
        if bitmap_resident:ext[bitmap_number]=[resident(0xb0,bits,instance=0) if int.from_bytes(a[:4],'little')==0xb0 else a for a in ext[bitmap_number]]
        else:
            for vcn,lcn,count in runs(bmp):
                at=vcn*4096;amount=min(len(bits)-at,count*4096)
                if amount>0:image[lcn*4096:lcn*4096+amount]=bits[at:at+amount]
    if full_base:
        provisional=[list_entry(a,base_ref) for a in base]
        provisional += [list_entry(a,(1 << 48)|n) for n,aa in ext.items() for a in aa]
        name='base-pad';entry_bytes=(26+len(name)*2+7)&~7
        list_bytes=sum(map(len,provisional))+entry_bytes
        descriptor=72 if nonresident_list else (24+list_bytes+7)&~7
        start=int.from_bytes(root[20:22],'little')
        room=size-start-sum(map(len,base))-descriptor-8
        header=(24+len(name)*2+7)&~7
        assert room>=header
        base.append(resident(0x80,bytes(room-header),name,instance=6))
    entries=[list_entry(a,base_ref) for a in base]
    entries += [list_entry(a,(1 << 48)|n) for n,aa in ext.items() for a in aa]
    entries.sort(key=lambda e:(int.from_bytes(e[:4],'little'),e[e[7]:e[7]+e[6]*2].decode('utf-16-le'),int.from_bytes(e[8:16],'little')))
    value=b''.join(entries)
    if nonresident_list:
        _,vol=record(image,6);allocation=next(a for _,a in attributes(vol) if int.from_bytes(a[:4],'little')==0x80)
        allocated=bytearray(stream(image,allocation))
        cluster=next(i for i in range(32,len(image)//4096-2) if not allocated[i//8] & (1 << (i%8)))
        allocated[cluster//8]|=1 << (cluster%8)
        for vcn,lcn,count in runs(allocation):
            at=vcn*4096;amount=min(len(allocated)-at,count*4096)
            if amount>0:image[lcn*4096:lcn*4096+amount]=allocated[at:at+amount]
        image[cluster*4096:(cluster+1)*4096]=value+bytes(4096-len(value))
        al=nonresident(pairs([(0,cluster,1)]),len(value),allocated=4096,kind=0x20,instance=5)
    else:al=resident(0x20,value,instance=5)
    base.append(al);base.sort(key=lambda a:int.from_bytes(a[:4],'little'))
    start=int.from_bytes(root[20:22],'little');new=root[:start]+b''.join(base)+b'\xff'*4+bytes(4)
    assert len(new)<=size
    struct.pack_into('<I',new,24,len(new));struct.pack_into('<H',new,40,7 if full_base else 6);new+=bytes(size-len(new))
    image[physical:physical+size]=pack(new)
    mirror=int.from_bytes(image[56:64],'little')*4096;image[mirror:mirror+size]=image[physical:physical+size]
    for n,aa in ext.items():
        at=_physical(mapping,n*size);image[at:at+size]=file_record(n,aa,size,base_ref)
    # Ensure an append needs a new mapping run instead of merging its last run.
    _,vol=record(image,6);allocation=next(a for _,a in attributes(vol) if int.from_bytes(a[:4],'little')==0x80)
    bit=mapping[0][1]+total;byte=bit//8
    for vcn,lcn,count in runs(allocation):
        if vcn*4096<=byte<(vcn+count)*4096:image[lcn*4096+byte-vcn*4096]|=1 << (bit%8);break
    return image
