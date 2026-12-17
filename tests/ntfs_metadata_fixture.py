# SPDX-License-Identifier: Apache-2.0
"""Original byte-level mutations of disposable host-formatted NTFS fixtures."""
import struct
from ntfs_fixture import resident


def unpack(data):
    result = bytearray(data)
    at, count = struct.unpack_from('<HH', result, 4)
    sequence = result[at:at+2]
    for n in range(1, count):
        assert result[n*512-2:n*512] == sequence
        result[n*512-2:n*512] = result[at+n*2:at+n*2+2]
    return result


def pack(data):
    result = bytearray(data)
    at, count = struct.unpack_from('<HH', result, 4)
    sequence = (struct.unpack_from('<H', result, at)[0]+1) % 65536 or 1
    struct.pack_into('<H', result, at, sequence)
    for n in range(1, count):
        result[at+n*2:at+n*2+2] = result[n*512-2:n*512]
        struct.pack_into('<H', result, n*512-2, sequence)
    return result


def attributes(data):
    at = struct.unpack_from('<H', data, 20)[0]
    while struct.unpack_from('<I', data, at)[0] != 0xffffffff:
        size = struct.unpack_from('<I', data, at+4)[0]
        assert size >= 24
        yield at, data[at:at+size]
        at += size


def runs(attribute):
    at = struct.unpack_from('<H', attribute, 32)[0]
    vcn, lcn = struct.unpack_from('<Q',attribute,16)[0], 0
    while attribute[at]:
        header = attribute[at]
        n, d = header & 15, header >> 4
        length = int.from_bytes(attribute[at+1:at+1+n], 'little')
        assert d
        lcn += int.from_bytes(attribute[at+1+n:at+1+n+d], 'little', signed=True)
        yield vcn, lcn, length
        vcn += length
        at += 1+n+d


def stream(image, attribute, offset=0, length=None):
    if not attribute[8]:
        start = struct.unpack_from('<H', attribute, 20)[0]
        return bytes(attribute[start:start+struct.unpack_from('<I', attribute, 16)[0]])
    if length is None: length = struct.unpack_from('<Q', attribute, 48)[0]
    result = bytearray()
    for vcn, lcn, count in runs(attribute):
        first = max(offset, vcn*4096)
        end = min(offset+length, (vcn+count)*4096)
        if first < end: result += image[lcn*4096+first-vcn*4096:lcn*4096+end-vcn*4096]
    assert len(result) == length
    return bytes(result)


def record_size(image):
    encoded=image[64]
    return encoded*4096 if encoded<128 else 1 << (256-encoded)


def _physical(mapping, offset):
    for vcn,lcn,count in mapping:
        if vcn*4096<=offset<(vcn+count)*4096:return lcn*4096+offset-vcn*4096
    raise AssertionError('record not reachable through known extents')


def mft_mapping(image):
    size=record_size(image);physical=struct.unpack_from('<Q',image,48)[0]*4096
    root=unpack(image[physical:physical+size])
    first=next(a for _,a in attributes(root) if int.from_bytes(a[:4],'little')==0x80 and not a[9]
               and not int.from_bytes(a[16:24],'little'))
    mapping=list(runs(first))
    lists=[a for _,a in attributes(root) if int.from_bytes(a[:4],'little')==0x20]
    if lists:
        entries=stream(image,lists[0]);at=0
        while at+26<=len(entries):
            length=int.from_bytes(entries[at+4:at+6],'little');assert length>=26
            if int.from_bytes(entries[at:at+4],'little')==0x80 and not entries[at+6]:
                low=int.from_bytes(entries[at+8:at+16],'little')
                reference=int.from_bytes(entries[at+16:at+24],'little');number=reference & 0xffffffffffff
                instance=int.from_bytes(entries[at+24:at+26],'little')
                location=_physical(mapping,number*size)
                part=unpack(image[location:location+size])
                attr=next(a for _,a in attributes(part) if int.from_bytes(a[:4],'little')==0x80
                          and not a[9] and int.from_bytes(a[14:16],'little')==instance)
                assert int.from_bytes(attr[16:24],'little')==low
                if low:mapping.extend(runs(attr))
            at+=length
    return size,root,first,mapping


def record(image, number):
    size,root,first,mapping=mft_mapping(image)
    location=_physical(mapping,number*size)
    return location,unpack(image[location:location+size])


def attribute_fragments(image, number, kind, name=''):
    _,base=record(image,number)
    lists=[a for _,a in attributes(base) if int.from_bytes(a[:4],'little')==0x20]
    if not lists:return [a for _,a in attributes(base) if int.from_bytes(a[:4],'little')==kind
                        and a[le16(a,10):le16(a,10)+a[9]*2].decode('utf-16-le')==name]
    result=[];value=stream(image,lists[0]);at=0
    while at+26<=len(value):
        length=le16(value,at+4);assert length>=26
        count,off=value[at+6:at+8]
        if int.from_bytes(value[at:at+4],'little')==kind and value[at+off:at+off+count*2].decode('utf-16-le')==name:
            reference=int.from_bytes(value[at+16:at+24],'little');instance=le16(value,at+24)
            _,part=record(image,reference & 0xffffffffffff)
            result.append(next(a for _,a in attributes(part) if int.from_bytes(a[:4],'little')==kind
                               and le16(a,14)==instance))
        at+=length
    return result


def le16(value,at):return int.from_bytes(value[at:at+2],'little')


def assembled(image,fragments):
    if not fragments[0][8]:return stream(image,fragments[0])
    length=int.from_bytes(fragments[0][48:56],'little');result=bytearray(length)
    for a in fragments:
        for vcn,lcn,count in runs(a):
            end=min(length,(vcn+count)*4096)
            if vcn*4096<end:result[vcn*4096:end]=image[lcn*4096:lcn*4096+end-vcn*4096]
    return bytes(result)


def legacy_log(image):
    """Keep the old data-only smoke test on its explicitly unsupported small log."""
    image = bytearray(image)
    at, data = record(image, 2)
    offset, _ = next((p, a) for p, a in attributes(data) if struct.unpack_from('<I', a)[0] == 0x80)
    struct.pack_into('<QQ', data, offset+48, 16384, 16384)
    image[at:at+len(data)] = pack(data)
    mirror = struct.unpack_from('<Q', image, 56)[0]*4096+2048
    image[mirror:mirror+record_size(image)] = image[at:at+record_size(image)]
    return image


def resident_mft_bitmap(image):
    image = bytearray(image)
    at, data = record(image, 0)
    offset, old = next((p, a) for p, a in attributes(data) if struct.unpack_from('<I', a)[0] == 0xb0)
    value = stream(image, old)
    replacement = resident(0xb0, value, instance=struct.unpack_from('<H', old, 14)[0])
    used = struct.unpack_from('<I', data, 24)[0]
    logical = data[:offset]+replacement+data[offset+len(old):used]
    struct.pack_into('<I', logical, 24, len(logical))
    logical += bytes(record_size(image)-len(logical))
    image[at:at+len(logical)] = pack(logical)
    mirror = struct.unpack_from('<Q', image, 56)[0]*4096
    image[mirror:mirror+record_size(image)] = image[at:at+record_size(image)]
    return image


def index_keys(image, number=5):
    """Independent traversal used to check stored FILE_NAME/index invariants."""
    _, directory = record(image, number)
    attrs = {struct.unpack_from('<I', a)[0]: a for _, a in attributes(directory)
             if struct.unpack_from('<I', a)[0] in (0x90, 0xa0)}
    root = stream(image, attrs[0x90])
    result = []
    visited = set()

    def walk(page, header):
        at = header+struct.unpack_from('<I', page, header)[0]
        end = header+struct.unpack_from('<I', page, header+4)[0]
        while at < end:
            length, size, flags = struct.unpack_from('<HHH', page, at+8)
            assert length >= 16
            if flags & 1:
                vcn = struct.unpack_from('<Q', page, at+length-8)[0]
                assert vcn not in visited
                visited.add(vcn)
                child = unpack(stream(image, attrs[0xa0], vcn*4096, 4096))
                walk(child, 24)
            if flags & 2: break
            result.append((struct.unpack_from('<Q',page,at)[0], bytes(page[at+16:at+16+size])))
            at += length
    walk(root, 16)
    return result


def legacy_sequence_width(image):
    """Represent an old clean prototype log; no active history is fabricated."""
    image=bytearray(image);_,rec=record(image,2)
    attr=next(a for _,a in attributes(rec) if int.from_bytes(a[:4],'little')==0x80)
    raw=bytearray(stream(image,attr));p=unpack(raw[:4096]);ra=le16(p,24)
    new_bits=int.from_bytes(p[ra+16:ra+20],'little');old_bits=new_bits+1
    def translate(lsn):
        return ((lsn >> (64-new_bits)) << (64-old_bits)) | (lsn & ((1 << (64-old_bits))-1)) if lsn else 0
    for slot in range(2):
        p=unpack(raw[slot*4096:(slot+1)*4096]);ra=le16(p,24);client=ra+le16(p,ra+22)
        struct.pack_into('<I',p,ra+16,old_bits)
        for at in (ra,client,client+8):struct.pack_into('<Q',p,at,translate(int.from_bytes(p[at:at+8],'little')))
        raw[slot*4096:(slot+1)*4096]=pack(p)
    for vcn,lcn,count in runs(attr):image[lcn*4096:(lcn+count)*4096]=raw[vcn*4096:(vcn+count)*4096]
    size,root,first,mapping=mft_mapping(image);initialized=int.from_bytes(first[56:64],'little')//size
    for n in range(initialized):
        at,r=record(image,n)
        struct.pack_into('<Q',r,8,translate(int.from_bytes(r[8:16],'little')))
        image[at:at+size]=pack(r)
        if n<4:
            mirror=int.from_bytes(image[56:64],'little')*4096+n*size
            image[mirror:mirror+size]=image[at:at+size]
    return image
