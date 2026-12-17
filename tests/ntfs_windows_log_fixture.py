# SPDX-License-Identifier: Apache-2.0
"""Original Windows-layout LFS fixtures, built from public facts, not OS images.

Records are packed together, can span pages and wrap, and use checkpoint
restart tables and independent transaction chains. No production emitter is used.
"""
import struct
from ntfs_metadata_fixture import attributes, record, stream, runs, pack, unpack, record_size


def _put16(b, at, n): struct.pack_into('<H', b, at, n)
def _put32(b, at, n): struct.pack_into('<I', b, at, n)
def _put64(b, at, n): struct.pack_into('<Q', b, at, n)


class Log:
    def __init__(self, size, version=1, start=None, client_sequence=7, restart_area=64, client_array=48):
        self.size, self.version = size, version
        self.first = 34 if version == 2 else 4
        self.page = self.first if start is None else start
        self.at, self.sequence = 64, 3
        self.bits = 67-size.bit_length()
        self.pages, self.previous, self.records = {}, {}, []
        self.client_sequence,self.restart_area,self.client_array=client_sequence,restart_area,client_array

    def lsn(self): return (self.sequence << (64-self.bits)) | ((self.page*4096+self.at)//8)

    def append(self, data, *, kind=1, tx=0x48, undo_next=None, flags=0):
        if 4096-self.at < 48: self.advance()
        lsn = self.lsn()
        header = bytearray(48)
        _put64(header,0,lsn)
        previous = self.previous.get(tx,0) if kind == 1 else 0
        _put64(header,8,previous)
        _put64(header,16,previous if undo_next is None else undo_next)
        _put32(header,24,len(data));_put16(header,28,self.client_sequence);_put32(header,32,kind)
        _put32(header,36,tx if kind==1 else 0)
        if len(data)>4096-self.at-48: flags |= 1
        _put16(header,40,flags)
        content=header+data
        left=0;locations=[]
        while left < len(content):
            p=self.pages.setdefault(self.page,bytearray(4096))
            _put64(p,8,lsn)
            n=min(len(content)-left,4096-self.at)
            p[self.at:self.at+n]=content[left:left+n]
            locations.append((self.page,self.at,n,left))
            self.at+=n;left+=n
            if self.at==4096:self.advance()
        padding=(-len(content))%8
        self.at+=padding
        if self.at>=4096:self.advance()
        if 4096-self.at<48:self.advance()
        if kind==1:self.previous[tx]=lsn
        self.records.append((lsn,locations,len(data)))
        return lsn

    def advance(self):
        self.page+=1;self.at=64
        if self.page*4096>=self.size:self.page=self.first;self.sequence+=1

    def operation(self, op, undo=1, redo=b'', old=b'', *, target=24, vcn=0, lcns=(), start=0,
                  roff=0, aoff=0, tx=0x48, undo_next=None, flags=0, padding=0):
        at=32+8*len(lcns);back=(at+len(redo)+7)&~7
        data=bytearray(max(back+len(old),padding,32+8*len(lcns)))
        struct.pack_into('<8H',data,0,op,undo,at,len(redo),back,len(old),target,len(lcns))
        _put16(data,16,roff);_put16(data,18,aoff);_put16(data,20,start//512);_put64(data,24,vcn)
        for n,lcn in enumerate(lcns):_put64(data,32+n*8,lcn)
        data[at:at+len(redo)]=redo;data[back:back+len(old)]=old
        return self.append(data,tx=tx,undo_next=undo_next,flags=flags)

    def patch(self, lsn, client):
        entry=next(r for r in self.records if r[0]==lsn)
        for page,at,n,offset in entry[1]:
            first=max(offset,48);end=min(offset+n,48+len(client))
            if first<end:self.pages[page][at+first-offset:at+end-offset]=client[first-48:end-48]

    def image(self, restart, oldest, current=None, clean=False):
        image=bytearray(b'\xff'*self.size)
        for number, p in self.pages.items():
            p[:4]=b'RCRD';_put16(p,4,40);_put16(p,6,9);_put16(p,40,0x4131)
            _put32(p,16,1);_put16(p,20,1);_put16(p,22,1);_put16(p,24,4096)
            _put64(p,32,struct.unpack_from('<Q',p,8)[0])
            image[number*4096:(number+1)*4096]=pack(p)
        usa=30 if self.restart_area==48 else 32
        p=bytearray(4096);p[:4]=b'RSTR';_put16(p,4,usa);_put16(p,6,9);_put16(p,usa,0x2211)
        _put32(p,16,4096);_put32(p,20,4096);_put16(p,24,self.restart_area)
        _put16(p,26,1 if self.version==1 else 0);_put16(p,28,self.version)
        a=self.restart_area;_put64(p,a,self.records[-1][0] if current is None else current)
        _put16(p,a+8,1);_put16(p,a+10,0xffff);_put16(p,a+12,0)
        _put16(p,a+14,2 if clean else 0)
        _put32(p,a+16,self.bits);_put16(p,a+20,self.client_array+160);_put16(p,a+22,self.client_array)
        _put64(p,a+24,self.size);_put16(p,a+36,48);_put16(p,a+38,64);_put32(p,a+40,17)
        c=a+self.client_array;_put64(p,c,oldest);_put64(p,c+8,restart)
        _put16(p,c+16,0xffff);_put16(p,c+18,0xffff);_put16(p,c+20,self.client_sequence)
        _put32(p,c+28,8);p[c+32:c+40]='NTFS'.encode('utf-16-le')
        image[:4096]=pack(p);image[4096:8192]=pack(p)
        return image


def _restart_table(size, values):
    result=bytearray(24+size*len(values));_put16(result,0,size);_put16(result,2,len(values))
    _put16(result,4,len(values))
    for n,v in enumerate(values):result[24+n*size:24+n*size+len(v)]=v
    return result


def windows_log(image, *, version=1, outcome='committed', tables=False, client_version=1,
                tail=False, wrap=False, no_space=False, newer=False, filename='small.txt',opcode=7,zero_redo=False,
                client_sequence=7,restart_area=64,client_array=48):
    image=bytearray(image)
    _, mft=record(image,0)
    mft_data=next(a for _,a in attributes(mft) if int.from_bytes(a[:4],'little')==0x80)
    reference=int.from_bytes(mft[16:18],'little')<<48
    from ntfs_metadata_fixture import index_keys
    number=next(ref & 0xffffffffffff for ref,value in index_keys(image)
                if value[66:].decode('utf-16-le')==filename)
    physical, child=record(image,number)
    roff,data_attr=next((at,a) for at,a in attributes(child) if int.from_bytes(a[:4],'little')==0x80 and not a[9])
    assert not data_attr[8]
    aoff=int.from_bytes(data_attr[20:22],'little');original=stream(image,data_attr)
    before=original[1:4];after=bytes(3) if zero_redo else b'WIN'
    _, log_record=record(image,2)
    log_attr=next(a for _,a in attributes(log_record) if int.from_bytes(a[:4],'little')==0x80)
    size=int.from_bytes(log_attr[48:56],'little')
    log=Log(size,version,size//4096-2 if wrap else None,client_sequence,restart_area,client_array)
    per=4096//record_size(image)
    if stream(image,log_attr)[:4]==b'RSTR':
        restart_page=unpack(stream(image,log_attr)[:4096]);ra=int.from_bytes(restart_page[24:26],'little')
        log.sequence=max(log.sequence,(int.from_bytes(restart_page[ra:ra+8],'little') >> (64-log.bits))+1)
    log.sequence=max(log.sequence,(int.from_bytes(child[8:16],'little') >> (64-log.bits))+1)
    oat=bytearray(40 if client_version else 44);_put32(oat,0,0xffffffff)
    _put64(oat,16 if client_version else 8,reference);_put32(oat,8 if client_version else 28,0x80)
    target=24
    kwargs=dict(target=target,vcn=number//per,lcns=[physical//4096],start=physical%4096,roff=roff,aoff=aoff+1,tx=24)
    pre=0
    if tables:
        pre=log.operation(opcode,7,after,before,flags=2 if zero_redo else 0,**kwargs)
    checkpoint_start=log.operation(0,tx=0x70)
    if wrap:
        # Keep the checkpoint on the old side of the ring while a single
        # packed, spanning bookkeeping record crosses the physical EOF.
        log.operation(0,tx=0x70,padding=12000)
    dump_lsns=[0]*4;lengths=[0]*4
    if tables:
        for which,value in [(0,_restart_table(len(oat),[oat]))]:
            dump_lsns[which]=log.operation(0x1d+which,redo=value,tx=0x70);lengths[which]=len(value)
        dpt=bytearray((32 if client_version else 36)+8);_put32(dpt,0,0xffffffff)
        _put32(dpt,4,target);_put32(dpt,8,4096);_put32(dpt,12,1)
        _put64(dpt,16 if client_version else 20,number//per);_put64(dpt,24 if client_version else 28,pre)
        _put64(dpt,32 if client_version else 36,physical//4096)
        value=_restart_table(len(dpt),[dpt]);dump_lsns[2]=log.operation(0x1f,redo=value,tx=0x70);lengths[2]=len(value)
        txn=bytearray(32);_put32(txn,0,0xffffffff);_put32(txn,4,1)
        _put64(txn,8,pre);_put64(txn,16,pre);_put64(txn,24,pre)
        value=_restart_table(32,[txn]);dump_lsns[3]=log.operation(0x20,redo=value,tx=0x70);lengths[3]=len(value)
    checkpoint=bytearray(112);_put32(checkpoint,0,client_version);_put64(checkpoint,8,checkpoint_start)
    for n in range(4):_put64(checkpoint,16+n*8,dump_lsns[n]);_put32(checkpoint,48+n*4,lengths[n])
    _put32(checkpoint,80,4096)
    restart=log.append(checkpoint,kind=2)
    log.operation(0x1a,tx=0x70);log.operation(0x1b,tx=0x70)
    if not tables:log.operation(0x1c,0,bytes(oat),target=target,tx=24)
    if not pre:pre=log.operation(opcode,7,after,before,flags=2 if zero_redo else 0,**kwargs)
    if outcome=='committed':log.operation(0x1a,tx=24);log.operation(0x1b,tx=24)
    elif outcome=='forgotten':log.operation(0x1b,tx=24,undo_next=0)
    elif outcome=='nonterminal-forget':log.operation(0x1b,tx=24)
    elif outcome=='prepared-forget':
        log.operation(0x19,tx=24);log.operation(0x1b,tx=24,undo_next=0)
    elif outcome=='prepared':log.operation(0x19,tx=24)
    elif outcome=='clr':
        # Unequal redo/undo sizes encode a resident resize. Restore the complete
        # suffix to the old EOF, as a Windows compensation record would do.
        log.operation(7,1,original[1:],b'',undo_next=0,**kwargs)
    if no_space:
        # Fill the retained ring with ordinary bookkeeping records. There is
        # deliberately no 160-page gap for a replacement recovery commit.
        for _ in range(12):log.operation(0,tx=0x70,padding=120000)
        log.operation(0x1a,tx=0x70);log.operation(0x1b,tx=0x70)
    raw=log.image(restart,min(pre,checkpoint_start),current=restart if newer else None)
    if tail:
        # Replace an invalid home log page with a newer USA-valid tail copy.
        first=next(iter(log.pages));copy_page=unpack(raw[first*4096:(first+1)*4096])
        if version==2:_put32(copy_page,60,first*4096)
        else:_put64(copy_page,8,first*4096)
        raw[2*4096:3*4096]=pack(copy_page)
        raw[first*4096+510]^=1
    for vcn,lcn,count in runs(log_attr):
        image[lcn*4096:(lcn+count)*4096]=raw[vcn*4096:(vcn+count)*4096]
    return image,original[:1]+(after if outcome in ('committed','forgotten') else before)+original[4:]


def repack_native_log(image, *, version=2, committed=True, wrap=True):
    """Repack snapshots into a foreign packed log with another client/transaction.

    This covers FILE initialization/deallocation, INDX, raw bitmap pages and
    named attributes with exact before/after bytes from a disposable operation.
    It does not claim to be a captured Windows transaction.
    """
    image=bytearray(image)
    _,rec=record(image,2)
    attr=next(a for _,a in attributes(rec) if int.from_bytes(a[:4],'little')==0x80)
    raw=stream(image,attr);log=Log(len(raw),version,len(raw)//4096-2 if wrap else None)
    start=log.operation(0,tx=0x70)
    if wrap:log.operation(0,tx=0x70,padding=12000)
    checkpoint=bytearray(112);_put32(checkpoint,0,1);_put64(checkpoint,8,start);_put32(checkpoint,80,4096)
    restart=log.append(checkpoint,kind=2)
    log.operation(0x1a,tx=0x70);log.operation(0x1b,tx=0x70)
    native=[unpack(raw[n:n+4096]) for n in range(4*4096,164*4096,4096) if raw[n:n+4]==b'RCRD']
    n=0;updates=0;types={}
    while n<len(native):
        p=native[n];header=p[64:112];size=int.from_bytes(header[24:28],'little')
        pages=(size+48)//4032
        payload=bytearray(p[112:])
        for more in range(1,pages):payload+=native[n+more][64:]
        n+=pages
        if int.from_bytes(header[32:36],'little')!=1:continue
        op,undo,at,length,back,old,target,count=struct.unpack_from('<8H',payload)
        if op in (0x1a,0x1b):continue
        if op==0x1c:types[target]=int.from_bytes(payload[at+8:at+12],'little')
        roff,aoff,sector=struct.unpack_from('<3H',payload,16)
        vcn=int.from_bytes(payload[24:32],'little')
        lcns=[int.from_bytes(payload[32+i*8:40+i*8],'little') for i in range(count)]
        prior=payload[back:back+old]
        if op==8 and types.get(target)==0xa0 and prior[:4]!=b'INDX':
            # Unallocated index storage has no logical page to undo. Allocation
            # bitmap and directory mapping rollback discard the new buffer.
            undo=0;prior=b''
        log.operation(op,undo,payload[at:at+length],prior,target=target,lcns=lcns,
                      vcn=vcn,start=sector*512,roff=roff,aoff=aoff,tx=0x98)
        updates+=op!=0x1c
    assert updates
    if committed:log.operation(0x1a,tx=0x98);log.operation(0x1b,tx=0x98)
    packed=log.image(restart,start)
    for vcn,lcn,count in runs(attr):image[lcn*4096:(lcn+count)*4096]=packed[vcn*4096:(vcn+count)*4096]
    return image


def bitmap_losers(image, *, overlap=False, repeat=False):
    """Two incomplete bit-range transactions; no allocation remains at the end."""
    image=bytearray(image)
    _,rec=record(image,6)
    bitmap=next(a for _,a in attributes(rec) if int.from_bytes(a[:4],'little')==0x80)
    bits=stream(image,bitmap)
    first=next(i for i in range(8,len(bits)*8-1) if not bits[i//8] & (1 << (i%8))
               and not bits[(i+1)//8] & (1 << ((i+1)%8)))
    _,rec2=record(image,2)
    attr=next(a for _,a in attributes(rec2) if int.from_bytes(a[:4],'little')==0x80)
    log=Log(int.from_bytes(attr[48:56],'little'),2)
    checkpoint=bytearray(112);_put32(checkpoint,0,1);_put32(checkpoint,80,4096)
    start=log.lsn();_put64(checkpoint,8,start);log.append(checkpoint,kind=2)
    oat=bytearray(40);_put32(oat,0,0xffffffff);_put32(oat,8,0x80)
    _put64(oat,16,(int.from_bytes(rec[16:18],'little') << 48)|6)
    log.operation(0x1c,0,oat,tx=0x48)
    lcns=[next(runs(bitmap))[1]]
    for tx,bit in ((0x48,first),(0x48 if repeat else 0x90,first if overlap or repeat else first+1)):
        value=struct.pack('<II',bit,1)
        log.operation(0x16 if repeat and log.previous.get(tx) and len(log.records)>2 else 0x15,
                      0x15 if repeat and len(log.records)>2 else 0x16,value,value,lcns=lcns,tx=tx)
    raw=log.image(start,start)
    for vcn,lcn,count in runs(attr):image[lcn*4096:(lcn+count)*4096]=raw[vcn*4096:(vcn+count)*4096]
    return image,bits


def missing_directory_update(image):
    """A committed extra FILE_NAME without its parent index entry is unsafe."""
    from ntfs_fixture import resident
    image=bytearray(image)
    from ntfs_metadata_fixture import index_keys
    number=next(ref & 0xffffffffffff for ref,value in index_keys(image)
                if value[66:].decode('utf-16-le')=='small.txt')
    physical,child=record(image,number)
    per=4096//record_size(image)
    value=next(stream(image,a) for _,a in attributes(child) if int.from_bytes(a[:4],'little')==0x30)
    value=bytearray(value[:66]);value[64]=9;value+=b'g\0h\0o\0s\0t\0.\0t\0x\0t\0'
    extra=bytearray(resident(0x30,value,instance=0x77));extra[22]=1
    end=next(at+len(a) for at,a in reversed(list(attributes(child))))
    _,mft=record(image,0);reference=int.from_bytes(mft[16:18],'little') << 48
    _,rec=record(image,2);attr=next(a for _,a in attributes(rec) if int.from_bytes(a[:4],'little')==0x80)
    log=Log(int.from_bytes(attr[48:56],'little'),2)
    start=log.lsn();checkpoint=bytearray(112);_put32(checkpoint,0,1);_put64(checkpoint,8,start);_put32(checkpoint,80,4096)
    log.append(checkpoint,kind=2)
    oat=bytearray(40);_put32(oat,0,0xffffffff);_put32(oat,8,0x80);_put64(oat,16,reference)
    log.operation(0x1c,0,oat)
    log.operation(5,6,extra,b'',vcn=number//per,lcns=[physical//4096],start=physical%4096,roff=end)
    log.operation(0x1a);log.operation(0x1b)
    raw=log.image(start,start)
    for vcn,lcn,count in runs(attr):image[lcn*4096:(lcn+count)*4096]=raw[vcn*4096:(vcn+count)*4096]
    return image
