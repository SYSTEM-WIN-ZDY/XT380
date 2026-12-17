#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build bounded metadata and a FAT extent map; regular data stays on the ISO."""
import argparse
import ctypes
import importlib.util
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("stream_index_encoder", ROOT / "tools/make_pak.py")
encoder = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = encoder
spec.loader.exec_module(encoder)
MAGIC = b"XJSTRM01"
MAX_INDEX = 64 << 20
MAX_EXTENTS = 65536


class CRC:
    """Original host-only C acceleration; no library is linked into the OS."""
    def __init__(self):
        self.work = tempfile.TemporaryDirectory(prefix="xj380-stream-crc-")
        source = Path(self.work.name) / "crc.c"
        source.write_text('''// SPDX-License-Identifier: Apache-2.0
#include <stddef.h>
#include <stdint.h>
uint32_t update(uint32_t state, const unsigned char *p, size_t bytes)
{
    static uint32_t table[256]; static int ready;
    if (!ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t x = i;
            for (unsigned bit = 0; bit < 8; ++bit) x = (x >> 1) ^ ((0U - (x & 1U)) & 0x82f63b78U);
            table[i] = x;
        }
        ready = 1;
    }
    while (bytes--) state = table[(state ^ *p++) & 255] ^ (state >> 8);
    return state;
}
''')
        library = Path(self.work.name) / "crc.so"
        compiler = shutil.which("clang") or shutil.which("cc")
        if not compiler:
            raise RuntimeError("a host C compiler is required for bounded package CRC scanning")
        subprocess.run([compiler, "-std=c11", "-O2", "-shared", "-fPIC", "-fno-builtin", "-nostdlib",
                        str(source), "-o", str(library)], check=True)
        self.library = ctypes.CDLL(str(library))
        self.function = self.library.update
        self.function.argtypes = (ctypes.c_uint32, ctypes.c_char_p, ctypes.c_size_t)
        self.function.restype = ctypes.c_uint32

    def update(self, state, data):
        if not isinstance(data, bytes):
            data = bytes(data)
        return self.function(state, data, len(data))

    def digest(self, data):
        return self.update(0xffffffff, data) ^ 0xffffffff

    def close(self):
        self.work.cleanup()


def exact(stream, count):
    data = stream.read(count)
    if len(data) != count:
        raise ValueError("truncated installer input")
    return data


def metadata(stream, offset, length, legacy, crc, *, validate=None):
    stream.seek(offset)
    header = exact(stream, 16 if legacy else 64)
    if header[:8] != (encoder.LEGACY_MAGIC if legacy else encoder.MAGIC):
        raise ValueError("unexpected contained package format")
    count = struct.unpack_from("<Q", header, 8 if legacy else 24)[0]
    if not count or count > encoder.MAX_ENTRIES:
        raise ValueError("excessive record count")
    if not legacy and (struct.unpack_from("<IIQ", header, 8) != (2, 64, length) or
                       header[48:56] != bytes(8) or crc.digest(header[:60]) != struct.unpack_from("<I", header, 60)[0]):
        raise ValueError("invalid PAK2 header")
    entries, aliases, body_crc, data_total = [], [], 0xffffffff, 0
    previous = None

    def part(count):
        nonlocal body_crc
        value = exact(stream, count)
        if not legacy:
            body_crc = crc.update(body_crc, value)
        return value

    for ordinal in range(1, count + 1):
        fixed = part(16 if legacy else 64)
        if legacy:
            name_bytes, kind, mode, payload_bytes = struct.unpack("<HHIQ", fixed)
            identity, attrs, attrs_bytes = ordinal, 0, 0
            uid = gid = nsec = seconds = 0
        else:
            record_bytes, name_bytes, kind, attrs, identity, payload_bytes, mode, uid, gid, nsec, seconds, attrs_bytes, zero = \
                struct.unpack("<QIHHQQIIIIqII", fixed)
            if zero or record_bytes != 64 + name_bytes + payload_bytes + attrs_bytes:
                raise ValueError("invalid PAK2 record length")
        if name_bytes > (511 if legacy else 4095) or payload_bytes > (4 << 30) or attrs_bytes > 65536:
            raise ValueError("record exceeds bounded metadata profile")
        name = part(name_bytes)
        encoder.canonical(name, 511 if legacy else 4095)
        if not legacy and previous is not None and name <= previous:
            raise ValueError("PAK2 paths are not strictly ordered")
        previous = name
        if legacy and (kind not in (encoder.REGULAR, encoder.DIRECTORY) or payload_bytes > 0xffffffff):
            raise ValueError("unsupported FAT32 copy profile")
        if stream.tell() > offset + length or payload_bytes > offset + length - stream.tell():
            raise ValueError("payload outside contained package")
        payload_offset = stream.tell()
        if kind == encoder.REGULAR:
            state, remaining = 0xffffffff, payload_bytes
            while remaining:
                value = part(min(1024 * 1024, remaining))
                state = crc.update(state, value)
                remaining -= len(value)
            payload = struct.pack("<QQII", payload_offset, payload_bytes, state ^ 0xffffffff, 0)
            data_total += payload_bytes
        else:
            if payload_bytes > 4095:
                raise ValueError("nonregular metadata is too large")
            payload = part(payload_bytes)
        raw_attrs = part(attrs_bytes)
        attributes, at = [], 0
        for _ in range(attrs):
            if at + 8 > len(raw_attrs):
                raise ValueError("truncated attributes")
            size, flags, value_bytes = struct.unpack_from("<HHI", raw_attrs, at)
            at += 8
            if flags or size + value_bytes > len(raw_attrs) - at:
                raise ValueError("invalid attributes")
            attributes.append((raw_attrs[at:at + size], raw_attrs[at + size:at + size + value_bytes]))
            at += size + value_bytes
        if at != len(raw_attrs):
            raise ValueError("trailing attributes")
        entry = encoder.Entry(name, kind, payload, mode, uid, gid, seconds, nsec, tuple(attributes))
        if kind == encoder.HARDLINK:
            aliases.append((entry, identity))
        elif not legacy and identity != ordinal:
            raise ValueError("invalid canonical inode identity")
        entries.append(entry)
    if stream.tell() != offset + length:
        raise ValueError("trailing package data")
    if not legacy:
        if body_crc ^ 0xffffffff != struct.unpack_from("<I", header, 56)[0] or \
                data_total != struct.unpack_from("<Q", header, 40)[0] or \
                sum(e.kind != encoder.HARDLINK for e in entries) != struct.unpack_from("<Q", header, 32)[0]:
            raise ValueError("PAK2 body CRC or declared budget mismatch")
    elif not any(e.path == b"/" for e in entries):
        entries.append(encoder.Entry(b"/", encoder.DIRECTORY, mode=0o755))
    for entry, identity in aliases:
        if not 1 <= identity <= len(entries):
            raise ValueError("invalid hardlink target")
        entry.link = entries[identity - 1].path
    encoded = encoder.encode(entries)
    if validate:
        validate(entries)
    return encoded


def encode_catalog(ext4, fat32, data_bytes, extents, crc, version=1):
    body = ext4 + fat32 + b"".join(struct.pack("<QQQ", *extent) for extent in extents)
    if len(body) + 128 > MAX_INDEX or len(extents) > MAX_EXTENTS:
        raise ValueError("stream metadata exceeds 64 MiB or extent budget")
    header = bytearray(128)
    struct.pack_into("<8sIIQQQQQQQQ", header, 0, MAGIC, version, 128, 128 + len(body), data_bytes, len(extents),
                     128, len(ext4), 128 + len(ext4), len(fat32), 128 + len(ext4) + len(fat32))
    struct.pack_into("<I", header, 120, crc.digest(body))
    struct.pack_into("<I", header, 124, crc.digest(header[:124]))
    return bytes(header) + body


def atomic(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        temporary.replace(path)
        temporary = None
    finally:
        if temporary:
            temporary.unlink(missing_ok=True)


def prepare(source, output, crc, *, validate_ext4=None):
    with source.open("rb") as stream:
        header = stream.read(64)
        size = source.stat().st_size
        if validate_ext4 and header[:8] != encoder.MAGIC:
            raise ValueError("a single ext4 PAK2 system package is required")
        if header[:8] == encoder.MAGIC:
            # Single ext4 media keeps only metadata resident, just like older
            # dual media. Payload offsets address the original file directly.
            ext4 = metadata(stream, 0, size, False, crc, validate=validate_ext4)
            fat32 = b""
        elif header[:8] == encoder.LEGACY_MAGIC:
            return False  # Compatibility media keeps its resident handoff.
        elif header[:8] == b"XJDUAL01":
            if len(header) != 64:
                raise ValueError("truncated dual package header")
            _, version, start, ext4_bytes, fat_start, fat_bytes = struct.unpack("<8sQQQQQ16x", header)
            if version != 1 or start != 64 or fat_start != 64 + ext4_bytes or fat_start + fat_bytes != size or any(header[48:]):
                raise ValueError("invalid dual package")
            ext4 = metadata(stream, start, ext4_bytes, False, crc)
            fat32 = metadata(stream, fat_start, fat_bytes, True, crc)
        else:
            raise ValueError("unknown system payload")
    atomic(output, encode_catalog(ext4, fat32, size, [], crc))
    return True


class FatVolume:
    """Read only the fresh image's BPB, mirrored FATs and two directory levels."""
    def __init__(self, path):
        self.stream = path.open("rb")
        bpb = exact(self.stream, 512)
        bps = struct.unpack_from("<H", bpb, 11)[0]
        sectors = struct.unpack_from("<I", bpb, 32)[0]
        reserved = struct.unpack_from("<H", bpb, 14)[0]
        fat_sectors = struct.unpack_from("<I", bpb, 36)[0]
        cluster_sectors = bpb[13]
        # mkfs.vfat can round down the BPB sector count to its synthetic disk
        # geometry, leaving padding at the end of a larger image file. All
        # source extents stay inside the declared FAT volume, never that tail.
        if bps != 512 or not sectors or not cluster_sectors or cluster_sectors & (cluster_sectors - 1) or \
                bpb[16] != 2 or bpb[510:] != b"\x55\xaa" or bpb[82:90] != b"FAT32   " or \
                sectors * bps > path.stat().st_size:
            self.stream.close()
            raise ValueError("unsupported source FAT32 geometry")
        if fat_sectors * 512 > MAX_INDEX:
            raise ValueError("source FAT exceeds bounded host metadata budget")
        self.cluster_bytes = cluster_sectors * 512
        self.data_start = (reserved + 2 * fat_sectors) * 512
        self.volume_bytes = sectors * 512
        self.clusters = (self.volume_bytes - self.data_start) // self.cluster_bytes
        self.root = struct.unpack_from("<I", bpb, 44)[0]
        self.stream.seek(reserved * 512)
        self.fat = exact(self.stream, fat_sectors * 512)
        for at in range(0, len(self.fat), 65536):
            if exact(self.stream, min(65536, len(self.fat) - at)) != self.fat[at:at + 65536]:
                raise ValueError("source FAT copies differ")

    def chain(self, cluster):
        while True:
            if not 2 <= cluster < self.clusters + 2 or cluster * 4 + 4 > len(self.fat):
                raise ValueError("invalid source cluster")
            yield cluster
            following = struct.unpack_from("<I", self.fat, cluster * 4)[0] & 0x0fffffff
            if following >= 0x0ffffff8:
                return
            if following <= cluster:
                raise ValueError("source profile requires increasing, acyclic cluster chains")
            cluster = following

    def physical(self, cluster):
        return self.data_start + (cluster - 2) * self.cluster_bytes

    def find(self, directory, wanted, is_directory):
        fragments, checksum = {}, None
        for cluster in self.chain(directory):
            self.stream.seek(self.physical(cluster))
            data = exact(self.stream, self.cluster_bytes)
            for at in range(0, len(data), 32):
                entry = data[at:at + 32]
                if not entry[0]:
                    raise ValueError("source path not found: " + wanted)
                if entry[0] == 0xe5:
                    fragments, checksum = {}, None
                    continue
                if entry[11] == 0x0f:
                    if entry[0] & 0x40:
                        fragments, checksum = {}, entry[13]
                    if entry[13] != checksum or entry[12] or entry[26:28] != bytes(2):
                        raise ValueError("invalid source long filename")
                    fragments[entry[0] & 31] = entry[1:11] + entry[14:26] + entry[28:32]
                    continue
                if entry[11] & 8:
                    fragments, checksum = {}, None
                    continue
                short = entry[:8].rstrip(b" ").decode("ascii")
                extension = entry[8:11].rstrip(b" ").decode("ascii")
                name = short + ("." + extension if extension else "")
                if fragments:
                    check = 0
                    for byte in entry[:11]:
                        check = (((check & 1) << 7) + (check >> 1) + byte) & 255
                    if check != checksum or set(fragments) != set(range(1, len(fragments) + 1)):
                        raise ValueError("invalid source long-name checksum")
                    raw = b"".join(fragments[i] for i in range(1, len(fragments) + 1))
                    units = [raw[i:i + 2] for i in range(0, len(raw), 2)]
                    end = next((i for i, unit in enumerate(units) if unit in (b"\0\0", b"\xff\xff")), len(units))
                    name = b"".join(units[:end]).decode("utf-16le")
                fragments, checksum = {}, None
                if name.casefold() == wanted.casefold():
                    if bool(entry[11] & 16) != is_directory:
                        raise ValueError("wrong source entry type")
                    first = (struct.unpack_from("<H", entry, 20)[0] << 16) | struct.unpack_from("<H", entry, 26)[0]
                    return first, struct.unpack_from("<I", entry, 28)[0]
        raise ValueError("source path not found: " + wanted)

    def file_extents(self, path):
        components = path.strip("/").split("/")
        directory = self.root
        for component in components[:-1]:
            directory, _ = self.find(directory, component, True)
        first, size = self.find(directory, components[-1], False)
        logical, result = 0, []
        for cluster in self.chain(first):
            if logical >= size:
                raise ValueError("source chain exceeds file length")
            physical, amount = self.physical(cluster), min(size - logical, self.cluster_bytes)
            if result and result[-1][1] + result[-1][2] == physical:
                start, prior, length = result[-1]
                result[-1] = start, prior, length + amount
            else:
                result.append((logical, physical, amount))
            logical += amount
        if logical != size or len(result) > MAX_EXTENTS:
            raise ValueError("source extent length/budget mismatch")
        return size, result

    def extents(self):
        return self.file_extents("installer/system-payload.pak")

    def indexed_boot(self, logical, crc):
        entries = [encoder.Entry(path, encoder.DIRECTORY, mode=0o755)
                   for path in (b"/", b"/EFI", b"/EFI/XJ380")]
        result = []
        for name in ("BOOTX64.EFI", "kernel.krl"):
            source = "installer/boot-files/EFI/XJ380/" + name
            size, extents = self.file_extents(source)
            if size < 64 or size > 100 * 1024 * 1024:
                raise ValueError("invalid independent boot file budget")
            state = 0xffffffff
            for _, physical, amount in extents:
                self.stream.seek(physical)
                remaining = amount
                while remaining:
                    value = exact(self.stream, min(remaining, 65536))
                    state = crc.update(state, value)
                    remaining -= len(value)
            descriptor = struct.pack("<QQII", logical, size, state ^ 0xffffffff, 0)
            entries.append(encoder.Entry(("/EFI/XJ380/" + name).encode(), encoder.REGULAR, descriptor, mode=0o644))
            rounded = (size + 511) // 512 * 512
            for i, (start, physical, amount) in enumerate(extents):
                if i + 1 == len(extents):
                    amount += rounded - size
                result.append((logical + start, physical, amount))
            logical += rounded
        return encoder.encode(entries), result, logical


def bind(metadata_path, image, output, crc, boot_files=False):
    data = metadata_path.read_bytes()
    if len(data) < 128 or len(data) > MAX_INDEX or data[:8] != MAGIC or \
            crc.digest(data[:124]) != struct.unpack_from("<I", data, 124)[0] or \
            crc.digest(data[128:]) != struct.unpack_from("<I", data, 120)[0]:
        raise ValueError("invalid prepared source metadata")
    count, ext4, ext4_bytes, fat32, fat_bytes, end = struct.unpack_from("<QQQQQQ", data, 32)
    if count or ext4 != 128 or fat32 != ext4 + ext4_bytes or end != fat32 + fat_bytes or end != len(data):
        raise ValueError("unexpected prepared metadata layout")
    volume = FatVolume(image)
    try:
        size, extents = volume.extents()
        original_size = size
        boot = data[fat32:end]
        if boot_files:
            if boot:
                raise ValueError("independent boot media requires a single ext4 system package")
            padded = (size + 511) // 512 * 512
            logical, physical, amount = extents[-1]
            extents[-1] = logical, physical, amount + padded - size
            boot, boot_extents, size = volume.indexed_boot(padded, crc)
            extents.extend(boot_extents)
    finally:
        volume.stream.close()
    if original_size != struct.unpack_from("<Q", data, 24)[0]:
        raise ValueError("source file changed before extent binding")
    atomic(output, encode_catalog(data[ext4:fat32], boot, size, extents, crc, version=2 if boot_files else 1))
    print(f"stream index: {output.stat().st_size} resident bytes, {len(extents)} source extents, {size} on-media bytes")


def boot_inputs(boot_root, payload_bytes):
    """Check the version 3 source budget before copying a large system package."""
    paths = [boot_root / "EFI/XJ380" / name for name in ("BOOTX64.EFI", "kernel.krl")]
    inputs = [(path, path.stat().st_size) for path in paths]
    if not all(64 <= size <= 100 << 20 for _, size in inputs):
        raise ValueError("invalid independent boot file budget")
    if payload_bytes + sum(size for _, size in inputs) > 0xffffffff:
        raise ValueError("logical source stream exceeds 4 GiB")
    return inputs


def files(metadata_path, source, output, crc, boot_root=None):
    """Version 3 binds logical stream ranges to named files, never disk sectors.

    The fixed file IDs are shared with the native reader: system PAK, EFI
    loader, installed kernel. Reformatting/copying the carrier cannot change
    these offsets within the individual files.
    """
    data = metadata_path.read_bytes()
    if len(data) < 128 or len(data) > MAX_INDEX or data[:8] != MAGIC or \
            crc.digest(data[:124]) != struct.unpack_from("<I", data, 124)[0] or \
            crc.digest(data[128:]) != struct.unpack_from("<I", data, 120)[0]:
        raise ValueError("invalid prepared source metadata")
    count, start, length, boot_start, boot_bytes, end = struct.unpack_from("<QQQQQQ", data, 32)
    if count or start != 128 or boot_start != start + length or boot_bytes or end != boot_start or end != len(data):
        raise ValueError("file-addressed media requires a single ext4 system package")
    size = source.stat().st_size
    if not size or size != struct.unpack_from("<Q", data, 24)[0] or size > 0xffffffff:
        raise ValueError("source file changed before file binding")
    bindings = [(0, 0, size)]
    boot = b""
    if boot_root is not None:
        entries = [encoder.Entry(path, encoder.DIRECTORY, mode=0o755)
                   for path in (b"/", b"/EFI", b"/EFI/XJ380")]
        for identity, (path, amount) in enumerate(boot_inputs(boot_root, size), 1):
            state = 0xffffffff
            with path.open("rb") as stream:
                for chunk in iter(lambda: stream.read(65536), b""):
                    state = crc.update(state, chunk)
            descriptor = struct.pack("<QQII", size, amount, state ^ 0xffffffff, 0)
            entries.append(encoder.Entry(("/EFI/XJ380/" + path.name).encode(), encoder.REGULAR,
                                         descriptor, mode=0o644))
            bindings.append((size, identity, amount))
            size += amount
        boot = encoder.encode(entries)
    atomic(output, encode_catalog(data[start:start + length], boot, size, bindings, crc, version=3))
    print(f"file stream index: {output.stat().st_size} resident bytes, {len(bindings)} files, {size} source bytes")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("prepare", "bind", "files"))
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--image", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--boot-files", action="store_true", help="index the independent EFI/XJ380 file tree")
    parser.add_argument("--payload", type=Path, help="original system PAK for file-addressed media")
    parser.add_argument("--boot-root", type=Path, help="independent EFI/XJ380 file tree")
    args = parser.parse_args()
    crc = CRC()
    try:
        if args.command == "prepare":
            prepare(args.source, args.output, crc)
        elif args.command == "files":
            if args.payload is None:
                parser.error("files requires --payload")
            files(args.source, args.payload, args.output, crc, args.boot_root)
        else:
            assert args.image, "--image is required for binding source extents"
            bind(args.source, args.image, args.output, crc, args.boot_files)
    finally:
        crc.close()


if __name__ == "__main__":
    main()
