# SPDX-License-Identifier: Apache-2.0
"""Original tiny NTFS-format fixtures for corruption and read-boundary tests.

These bytes encode public on-disk structures. No external filesystem code,
binary image or proprietary user data is included.
"""
import struct


CLUSTER = 4096
RECORD = 1024
MFT = 4 * CLUSTER
REFERENCE = 1 << 48


def aligned(value):
    return (value + 7) & ~7


def resident(kind, value, name="", flags=0, instance=None):
    encoded = name.encode("utf-16-le")
    offset = aligned(24 + len(encoded))
    result = bytearray(aligned(offset + len(value)))
    struct.pack_into("<IIBBHHH", result, 0, kind, len(result), 0, len(encoded) // 2,
                     24 if name else 0, flags, kind // 16 if instance is None else instance)
    struct.pack_into("<IH", result, 16, len(value), offset)
    result[24:24 + len(encoded)] = encoded
    result[offset:offset + len(value)] = value
    return result


def nonresident(mapping, size, initialized=None, *, sparse=False, allocated=None,
                kind=0x80, name="", lowest=0, highest=None, instance=2):
    encoded = name.encode("utf-16-le")
    header = 72 if sparse else 64
    offset = aligned(header + len(encoded))
    result = bytearray(aligned(offset + len(mapping)))
    struct.pack_into("<IIBBHHH", result, 0, kind, len(result), 1, len(encoded)//2,
                     header if name else 0, 0x8000 if sparse else 0, instance)
    struct.pack_into("<QQH", result, 16, lowest,
                     (size + CLUSTER - 1) // CLUSTER - 1 if highest is None else highest, offset)
    result[header:header + len(encoded)] = encoded
    struct.pack_into("<QQQ", result, 40, size if allocated is None else allocated, size,
                     size if initialized is None else initialized)
    if sparse:
        struct.pack_into("<Q", result, 64, size if allocated is None else allocated)
    result[offset:offset + len(mapping)] = mapping
    return result


def standard(flags=0, case_sensitive=False):
    value = bytearray(48)
    struct.pack_into("<QQQQI", value, 0, *([116444736000000000 + 1700000000 * 10000000] * 4), flags)
    struct.pack_into("<I", value, 40, int(case_sensitive))
    return resident(0x10, value)


def record(number, attributes, *, directory=False, owner=0, sequence=1):
    result = bytearray(RECORD)
    result[:4] = b"FILE"
    struct.pack_into("<HH", result, 4, 48, RECORD // 512 + 1)
    struct.pack_into("<HHHH", result, 16, sequence, 1, 56, 3 if directory else 1)
    struct.pack_into("<I", result, 28, RECORD)
    struct.pack_into("<Q", result, 32, owner)
    struct.pack_into("<I", result, 44, number)
    offset = 56
    for attribute in attributes:
        result[offset:offset + len(attribute)] = attribute
        offset += len(attribute)
    struct.pack_into("<I", result, offset, 0xffffffff)
    struct.pack_into("<I", result, 24, offset + 8)
    if offset + 8 > RECORD:
        raise ValueError("fixture record overflow")
    struct.pack_into("<H", result, 48, 0xa55a)
    for index in range(RECORD // 512):
        trailer = (index + 1) * 512 - 2
        result[50 + index * 2:52 + index * 2] = result[trailer:trailer + 2]
        struct.pack_into("<H", result, trailer, 0xa55a)
    return result


def directory(parent, entries):
    value = bytearray(32)
    struct.pack_into("<IIIb", value, 0, 0x30, 1, 4096, 1)
    for name, number, is_directory, size in entries:
        encoded = name.encode("utf-16-le")
        key = bytearray(66 + len(encoded))
        struct.pack_into("<Q", key, 0, REFERENCE | parent)
        struct.pack_into("<QQI", key, 40, size, size, 0x10000000 if is_directory else 0x20)
        key[64:66] = bytes([len(encoded) // 2, 1])
        key[66:] = encoded
        item = bytearray(aligned(16 + len(key)))
        struct.pack_into("<QHHH", item, 0, REFERENCE | number, len(item), len(key), 0)
        item[16:16 + len(key)] = key
        value.extend(item)
    end = bytearray(16)
    struct.pack_into("<HHH", end, 8, 16, 0, 2)
    value.extend(end)
    struct.pack_into("<III", value, 16, 16, len(value) - 16, len(value) - 16)
    return resident(0x90, value, "$I30")


def fixture(*, dirty=False, initialized_log=False, hibernation=False):
    image = bytearray(128 * CLUSTER)
    image[3:11] = b"NTFS    "
    struct.pack_into("<HB", image, 11, 512, 8)
    struct.pack_into("<QQQ", image, 40, len(image) // 512, 4, 120)
    image[64], image[68] = 246, 244  # 2^10 and 2^12.
    image[510:512] = b"\x55\xaa"
    volume = bytearray(12)
    volume[8:10] = b"\x03\x01"
    struct.pack_into("<H", volume, 10, int(dirty))
    root_entries = [("hello.txt", 24, False, 6), ("fragmented.bin", 25, False, 8192),
                    ("hole.bin", 26, False, 8192), ("nested", 27, True, 0)]
    if hibernation:
        root_entries.append(("HiBeRfIl.SyS", 24, False, 6))
    records = {
        0: record(0, [nonresident(b"\x11\x08\x04\0", 8 * CLUSTER)]),
        2: record(2, [standard(), resident(0x80, b"RSTR" + bytes(28) if initialized_log else b"\xff" * 32)]),
        3: record(3, [standard(), resident(0x70, volume)]),
        5: record(5, [standard(), directory(5, root_entries)], directory=True),
        10: record(10, [standard(), nonresident(b"\x11\x20\x40\0", 32 * CLUSTER)]),
        24: record(24, [standard(), resident(0x80, b"hello\n")]),
        # The second LCN delta is negative: 30 -> 28. VDL excludes the tail.
        25: record(25, [standard(), nonresident(b"\x11\x01\x1e\x11\x01\xfe\0", 8192, 6000)]),
        26: record(26, [standard(0x200), nonresident(b"\x11\x01\x1f\x01\x01\0", 8192,
                                                   sparse=True, allocated=4096)]),
        27: record(27, [standard(), directory(27, [("inside.txt", 28, False, 7)])], directory=True),
        28: record(28, [standard(), resident(0x80, b"nested\n")]),
    }
    for number, raw in records.items():
        image[MFT + number * RECORD:MFT + (number + 1) * RECORD] = raw
    image[30 * CLUSTER:31 * CLUSTER] = b"A" * CLUSTER
    image[28 * CLUSTER:29 * CLUSTER] = b"B" * CLUSTER
    image[31 * CLUSTER:32 * CLUSTER] = b"C" * CLUSTER
    table = list(range(65536))
    for index in range(26):
        table[ord('a') + index] = ord('A') + index
    table[0x00e4], table[0x00f6], table[0x00fc] = 0x00c4, 0x00d6, 0x00dc
    image[64 * CLUSTER:96 * CLUSTER] = struct.pack('<65536H', *table)
    return image


def attribute_list(entries):
    """Entries: (type, instance, record number, lowest VCN, optional name)."""
    value = bytearray()
    for kind, instance, number, lowest, name in entries:
        encoded = name.encode('utf-16-le')
        item = bytearray(aligned(26 + len(encoded)))
        struct.pack_into('<IHBBQQH', item, 0, kind, len(item), len(encoded)//2,
                         26 if encoded else 0, lowest, REFERENCE | number, instance)
        item[26:26 + len(encoded)] = encoded
        value.extend(item)
    return value


def restart_page(*, lsn=0x880, clean=True, revision=1, major=2, size=4096, log_size=16384, active=True):
    """Original LFS layout fixture; no transaction/recovery implementation."""
    result = bytearray(size)
    result[:4] = b'RSTR'
    struct.pack_into('<HH', result, 4, 32, size//512 + 1)
    struct.pack_into('<IIHHH', result, 16, size, size, 64, 1 if major == 1 else 0, major)
    bits = 64 - ((log_size - 1).bit_length() - 3)
    struct.pack_into('<QHHHHIHHQ', result, 64, lsn, 1, 0xffff if active else 0,
                     0 if active else 0xffff, 2 if clean else 0, bits, 208, 48, log_size)
    struct.pack_into('<IHHI', result, 96, 0, 48, 64, revision)
    struct.pack_into('<QQHHH', result, 112, lsn if active else 0, lsn if active else 0,
                     0xffff, 0xffff, 1)
    struct.pack_into('<I', result, 140, 8)
    result[144:152] = 'NTFS'.encode('utf-16-le')
    struct.pack_into('<H', result, 32, 0xa55a)
    for index in range(size//512):
        trailer = (index + 1)*512 - 2
        result[34 + index*2:36 + index*2] = result[trailer:trailer+2]
        struct.pack_into('<H', result, trailer, 0xa55a)
    return result


def with_restart_log(image, first=None, second=None):
    first = restart_page() if first is None else first
    second = restart_page(revision=2) if second is None else second
    image[MFT + 2*RECORD:MFT + 3*RECORD] = record(2, [standard(), nonresident(b'\x11\x04\x60\0', 16384)])
    image[96*CLUSTER:100*CLUSTER] = first + second + bytes(8192)
    return image


def with_extension(image, *, nonresident_list=False, mft=False):
    base_number, extension_number = (0, 16) if mft else (25, 17)
    owner = REFERENCE | base_number
    initial = nonresident(b'\x11\x04\x04\0', 8*CLUSTER, highest=3) if mft else \
              nonresident(b'\x11\x01\x1e\0', 8192, 6000, highest=0)
    continuation = nonresident(b'\x11\x04\x28\0', 0, lowest=4, highest=7) if mft else \
                   nonresident(b'\x11\x01\x1c\0', 0, lowest=1, highest=1)
    entries = [(0x80, 2, base_number, 0, ''),
               (0x80, 2, extension_number, 4 if mft else 1, '')]
    if not mft:
        entries.insert(0, (0x10, 1, base_number, 0, ''))
    listing = attribute_list(entries)
    if nonresident_list:
        stream = nonresident(b'\x11\x01\x70\0', len(listing), allocated=CLUSTER,
                             highest=0, kind=0x20, instance=3)
        image[112*CLUSTER:112*CLUSTER + len(listing)] = listing
    else:
        stream = resident(0x20, listing, instance=3)
    attributes = [stream, initial] if mft else [standard(), stream, initial]
    if mft:
        remainder = bytes(image[MFT+4*CLUSTER:MFT+8*CLUSTER])
        image[40*CLUSTER:44*CLUSTER] = remainder
        image[MFT+4*CLUSTER:MFT+8*CLUSTER] = bytes(4*CLUSTER)
    image[MFT+base_number*RECORD:MFT+(base_number+1)*RECORD] = record(base_number, attributes)
    location = MFT + extension_number*RECORD
    if mft:
        # The extension itself must be in the initial map, before its tail.
        extension_number = 15
        entries[-1] = (0x80, 2, extension_number, 4, '')
        listing = attribute_list(entries)
        stream = resident(0x20, listing, instance=3)
        image[MFT:MFT+RECORD] = record(0, [stream, initial])
        location = MFT + extension_number*RECORD
    image[location:location+RECORD] = record(extension_number, [continuation], owner=owner)
    return image


def p2_volume():
    """Windows-style clean log/case/extension metadata; not a Windows-produced image."""
    image = fixture()
    root_entries = [('resident.txt', 24, False, 22), ('nonresident.bin', 25, False, 12000),
                    ('中文-🌟.txt', 28, False, len('只读 NTFS\n'.encode())),
                    ('Äpfel.txt', 28, False, len('只读 NTFS\n'.encode())),
                    ('CaseSensitive', 29, True, 0)]
    root_index = directory(5, root_entries)
    # Add a DOS alias by extending the resident index value before its last key.
    alias_index = directory(5, [('RESIDE~1.TXT', 24, False, 22)])
    value_offset = struct.unpack_from('<H', root_index, 20)[0]
    alias_offset = struct.unpack_from('<H', alias_index, 20)[0]
    value = bytearray(root_index[value_offset:value_offset + struct.unpack_from('<I', root_index, 16)[0]])
    alias_value = alias_index[alias_offset:alias_offset + struct.unpack_from('<I', alias_index, 16)[0]]
    key = bytearray(alias_value[32:-16])
    key[16+65] = 2
    value[-16:-16] = key
    struct.pack_into('<II', value, 20, len(value)-16, len(value)-16)
    image[MFT+5*RECORD:MFT+6*RECORD] = record(5, [standard(), resident(0x90, value, '$I30')], directory=True)
    image[MFT+24*RECORD:MFT+25*RECORD] = record(24, [standard(), resident(0x80, b'NTFS resident fixture\n')])
    image[MFT+28*RECORD:MFT+29*RECORD] = record(28, [standard(), resident(0x80, '只读 NTFS\n'.encode())])
    image[MFT+29*RECORD:MFT+30*RECORD] = record(29, [standard(case_sensitive=True),
        directory(29, [('Exact.txt', 24, False, 22)])], directory=True)
    listing = attribute_list([(0x10, 1, 25, 0, ''), (0x80, 2, 25, 0, ''), (0x80, 2, 17, 1, '')])
    image[MFT+25*RECORD:MFT+26*RECORD] = record(25, [standard(), resident(0x20, listing, instance=3),
        nonresident(b'\x11\x01\x1e\0', 12000, allocated=3*CLUSTER, highest=0)])
    image[MFT+17*RECORD:MFT+18*RECORD] = record(17, [
        nonresident(b'\x11\x02\x1c\0', 0, lowest=1, highest=2)], owner=REFERENCE | 25)
    content = bytes((i*79+17)%256 for i in range(12000))
    image[30*CLUSTER:31*CLUSTER] = content[:CLUSTER]
    image[28*CLUSTER:28*CLUSTER+len(content)-CLUSTER] = content[CLUSTER:]
    return with_restart_log(with_extension(image, mft=True))


def p3_volume():
    """Original fully allocated tiny image for overwrite/metadata protection tests."""
    image = p2_volume()
    numbers = [*range(12), 15, 17, *range(24,30)]
    bitmap = sum(1 << number for number in numbers).to_bytes(4, 'little')
    listing = attribute_list([(0x80, 2, 0, 0, ''), (0x80, 2, 15, 4, ''), (0xb0, 11, 0, 0, '')])
    records = {
        0: record(0, [resident(0x20, listing, instance=3),
                      nonresident(b'\x11\x04\x04\0', 8*CLUSTER, highest=3), resident(0xb0, bitmap)]),
        1: record(1, [standard(), nonresident(b'\x11\x01\x78\0', CLUSTER)]),
        4: record(4, [standard(), resident(0x80, b'')]),
        6: record(6, [standard(), resident(0x80, b'\xff'*16)]),
        7: record(7, [standard(), nonresident(b'\x11\x04\x00\0', 4*CLUSTER)]),
        8: record(8, [standard(), resident(0x80, b'')]),
        9: record(9, [standard(), resident(0x80, b'')]),
        11: record(11, [standard(), directory(11, [])], directory=True),
    }
    for number, value in records.items():
        image[MFT+number*RECORD:MFT+(number+1)*RECORD] = value
    return image
