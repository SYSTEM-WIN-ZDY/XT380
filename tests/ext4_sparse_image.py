# SPDX-License-Identifier: Apache-2.0
"""Bounded sparse-file helpers for large ext4 host fixtures.

These helpers never read a whole logical image. SEEK_DATA/SEEK_HOLE support is
required rather than falling back to a multi-terabyte linear copy. The sparse
fingerprint records canonical nonzero pages. This avoids treating a host's
page-cache-dependent unwritten-extent classification as a content change. It
is not SHA-256 of the whole logical byte stream or a filesystem correctness
oracle; Linux e2fsck remains the independent filesystem oracle.
"""
import errno
import hashlib
import os
from pathlib import Path
import stat
import struct


PAGE_BYTES = 4096
DEFAULT_COPY_BUDGET = 256 * 1024 * 1024
OVERLAY_MAGIC = b"XJSPRS1\0"


def regular_readonly(path):
    descriptor = os.open(path, os.O_RDONLY | os.O_NOFOLLOW)
    try:
        identity = os.fstat(descriptor)
        if not stat.S_ISREG(identity.st_mode) or not 0 < identity.st_size < 1 << 63:
            raise ValueError("a nonempty regular sparse image is required")
        return descriptor, identity
    except BaseException:
        os.close(descriptor)
        raise


def pread_exact(descriptor, size, offset):
    if size < 0 or offset < 0:
        raise ValueError("negative read range")
    chunks = []
    remaining = size
    while remaining:
        chunk = os.pread(descriptor, remaining, offset)
        if not chunk:
            raise EOFError("short sparse image read")
        chunks.append(chunk)
        remaining -= len(chunk)
        offset += len(chunk)
    return b"".join(chunks)


def pwrite_all(descriptor, data, offset):
    data = memoryview(data)
    while data:
        written = os.pwrite(descriptor, data, offset)
        if not written:
            raise OSError("short sparse image write")
        offset += written
        data = data[written:]


def allocated_extents(descriptor, length, budget=DEFAULT_COPY_BUDGET):
    if not hasattr(os, "SEEK_DATA") or not hasattr(os, "SEEK_HOLE"):
        raise RuntimeError("SEEK_DATA/SEEK_HOLE is required for bounded sparse copies")
    result = []
    cursor = total = 0
    while cursor < length:
        try:
            first = os.lseek(descriptor, cursor, os.SEEK_DATA)
        except OSError as error:
            if error.errno == errno.ENXIO:
                break
            raise RuntimeError("sparse extent enumeration is unsupported") from error
        if first >= length:
            break
        try:
            last = min(length, os.lseek(descriptor, first, os.SEEK_HOLE))
        except OSError as error:
            raise RuntimeError("sparse hole enumeration is unsupported") from error
        if not cursor <= first < last <= length:
            raise ValueError("invalid sparse extent range")
        total += last - first
        if total > budget:
            raise ValueError("sparse fixture exceeds the physical copy/read budget")
        result.append((first, last))
        cursor = last
    return result


def sparse_fingerprint(path, budget=DEFAULT_COPY_BUDGET):
    descriptor, identity = regular_readonly(path)
    try:
        digest = hashlib.sha256(struct.pack("<Q", identity.st_size))
        extents = allocated_extents(descriptor, identity.st_size, budget)
        previous = -1
        for first, last in extents:
            for offset in range(first & ~(PAGE_BYTES - 1), last, PAGE_BYTES):
                if offset == previous:
                    continue
                previous = offset
                data = pread_exact(descriptor, min(identity.st_size - offset, PAGE_BYTES), offset)
                if any(data):
                    digest.update(struct.pack("<QI", offset, len(data)))
                    digest.update(data)
        return {"logical_bytes": identity.st_size, "allocated_bytes": identity.st_blocks * 512,
                "extent_bytes": sum(last - first for first, last in extents),
                "nonzero_page_fingerprint": digest.hexdigest(),
                "mtime_ns": identity.st_mtime_ns, "ctime_ns": identity.st_ctime_ns}
    finally:
        os.close(descriptor)


def clone_sparse(source, destination, budget=DEFAULT_COPY_BUDGET):
    """Create a new owned file while refusing unbounded copying or overwrite."""
    source_fd, identity = regular_readonly(source)
    destination_fd = None
    created = False
    try:
        extents = allocated_extents(source_fd, identity.st_size, budget)
        destination_fd = os.open(destination, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
        created = True
        os.ftruncate(destination_fd, identity.st_size)
        for first, last in extents:
            for offset in range(first, last, 1024 * 1024):
                data = pread_exact(source_fd, min(last - offset, 1024 * 1024), offset)
                pwrite_all(destination_fd, data, offset)
        os.fsync(destination_fd)
    except BaseException:
        if created:
            Path(destination).unlink()
        raise
    finally:
        if destination_fd is not None:
            os.close(destination_fd)
        os.close(source_fd)


def apply_overlay(source, destination, overlay, budget=DEFAULT_COPY_BUDGET):
    """Materialize the durable pages emitted by ext4_sparse_test_device.h."""
    overlay = Path(overlay)
    with overlay.open("rb") as stream:
        header = stream.read(24)
        if len(header) != 24 or header[:8] != OVERLAY_MAGIC:
            raise ValueError("invalid sparse overlay header")
        length, count = struct.unpack_from("<QQ", header, 8)
        if count > budget // PAGE_BYTES or overlay.stat().st_size != 24 + count * (8 + PAGE_BYTES):
            raise ValueError("invalid or excessive sparse overlay length")
        if Path(source).stat().st_size != length:
            raise ValueError("sparse overlay source length mismatch")
        # Validate all page addresses before creating a materialized target.
        previous = -1
        for _ in range(count):
            record = stream.read(8 + PAGE_BYTES)
            offset, = struct.unpack_from("<Q", record)
            if offset % PAGE_BYTES or offset <= previous or offset >= length or PAGE_BYTES > length - offset:
                raise ValueError("invalid, duplicated or unsorted sparse overlay page")
            previous = offset
        clone_sparse(source, destination, budget)
        descriptor = os.open(destination, os.O_RDWR | os.O_NOFOLLOW)
        try:
            stream.seek(24)
            for _ in range(count):
                record = stream.read(8 + PAGE_BYTES)
                offset, = struct.unpack_from("<Q", record)
                pwrite_all(descriptor, record[8:], offset)
            os.fsync(descriptor)
        finally:
            os.close(descriptor)


class Ext4Metadata:
    """Only geometry/descriptor fields needed to assert large-fixture coverage.

    Parsing here is not an independent ext4 validator; Linux e2fsck remains the
    independent metadata/namespace oracle after native writes and recovery.
    """

    def __init__(self, path):
        self.path = Path(path)
        self.descriptor, identity = regular_readonly(path)
        self.bytes = identity.st_size
        try:
            superblock = pread_exact(self.descriptor, 1024, 1024)
            if struct.unpack_from("<H", superblock, 0x38)[0] != 0xEF53:
                raise ValueError("ext4 superblock magic is missing")
            shift, = struct.unpack_from("<I", superblock, 0x18)
            if shift > 6:
                raise ValueError("unsupported fixture block size")
            self.block_bytes = 1024 << shift
            self.wide = bool(struct.unpack_from("<I", superblock, 0x60)[0] & 0x80)
            self.blocks = struct.unpack_from("<I", superblock, 4)[0]
            if self.wide:
                self.blocks |= struct.unpack_from("<I", superblock, 0x150)[0] << 32
            self.first_data = struct.unpack_from("<I", superblock, 0x14)[0]
            self.blocks_per_group = struct.unpack_from("<I", superblock, 0x20)[0]
            self.inodes_per_group = struct.unpack_from("<I", superblock, 0x28)[0]
            self.inode_bytes = struct.unpack_from("<H", superblock, 0x58)[0]
            self.descriptor_bytes = struct.unpack_from("<H", superblock, 0xFE)[0] if self.wide else 32
            if not self.blocks_per_group or not self.inodes_per_group or self.blocks <= self.first_data:
                raise ValueError("invalid ext4 fixture geometry")
            if self.blocks * self.block_bytes > self.bytes or self.descriptor_bytes < (64 if self.wide else 32):
                raise ValueError("ext4 fixture geometry exceeds the image")
            self.groups = (self.blocks - self.first_data + self.blocks_per_group - 1) // self.blocks_per_group
            self.gdt_offset = (self.first_data + 1) * self.block_bytes
            if self.groups * self.descriptor_bytes > DEFAULT_COPY_BUDGET:
                raise ValueError("fixture descriptor table exceeds metadata read budget")
        except BaseException:
            self.close()
            raise

    def close(self):
        if self.descriptor is not None:
            os.close(self.descriptor)
            self.descriptor = None

    def __enter__(self):
        return self

    def __exit__(self, _type, _value, _traceback):
        self.close()

    def group(self, index):
        if not 0 <= index < self.groups:
            raise ValueError("fixture group index is out of range")
        value = pread_exact(self.descriptor, self.descriptor_bytes,
                            self.gdt_offset + index * self.descriptor_bytes)

        def wide_block(low, high):
            number = struct.unpack_from("<I", value, low)[0]
            if self.wide:
                number |= struct.unpack_from("<I", value, high)[0] << 32
            return number

        return {"block_bitmap": wide_block(0, 0x20), "inode_bitmap": wide_block(4, 0x24),
                "inode_table": wide_block(8, 0x28), "flags": struct.unpack_from("<H", value, 0x12)[0],
                "free_blocks": struct.unpack_from("<H", value, 0xC)[0] |
                (struct.unpack_from("<H", value, 0x2C)[0] << 16 if self.wide else 0),
                "free_inodes": struct.unpack_from("<H", value, 0xE)[0] |
                (struct.unpack_from("<H", value, 0x2E)[0] << 16 if self.wide else 0)}
