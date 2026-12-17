# SPDX-License-Identifier: Apache-2.0
"""Read small progress files from owned GPT/ext4 guests without scanning the disk.

Live metadata can be between journal writes. A failed lookup means not ready;
the runners still extract and validate every result after the guest exits.
"""
import os
from pathlib import Path
import stat
import struct


class GuestExt4:
    def __init__(self, path):
        self.fd = os.open(Path(path), os.O_RDONLY)
        self.read_bytes = 0
        try:
            header = os.pread(self.fd, 512, 512)
            if header[:8] != b"EFI PART":
                raise ValueError("expected an owned GPT guest image")
            table = struct.unpack_from("<Q", header, 72)[0] * 512
            entry_size = struct.unpack_from("<I", header, 84)[0]
            if not 128 <= entry_size <= 4096:
                raise ValueError("invalid GPT entry size")
            entry = os.pread(self.fd, entry_size, table)
            first, last = struct.unpack_from("<QQ", entry, 32)
            self.base, self.limit = first * 512, (last - first + 1) * 512
            if not first or last < first or self.base + self.limit > os.fstat(self.fd).st_size:
                raise ValueError("invalid root partition")
            superblock = self._read(1024, 1024)
            if struct.unpack_from("<H", superblock, 56)[0] != 0xEF53:
                raise ValueError("expected ext4 root in the first partition")
            shift = struct.unpack_from("<I", superblock, 24)[0]
            if shift > 2:
                raise ValueError("unsupported ext4 block size")
            self.block = 1024 << shift
            self.inodes = struct.unpack_from("<I", superblock, 0)[0]
            self.ipg = struct.unpack_from("<I", superblock, 40)[0]
            self.isize = struct.unpack_from("<H", superblock, 88)[0]
            self.desc = max(32, struct.unpack_from("<H", superblock, 254)[0])
            if not self.ipg or not 128 <= self.isize <= self.block or self.desc not in (32, 64):
                raise ValueError("unsupported ext4 geometry")
        except BaseException:
            self.close()
            raise

    def close(self):
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def _read(self, offset, size):
        if offset < 0 or size < 0 or offset > self.limit or size > self.limit - offset:
            raise ValueError("ext4 read outside root partition")
        result = os.pread(self.fd, size, self.base + offset)
        self.read_bytes += len(result)
        if len(result) != size:
            raise ValueError("short image read")
        return result

    def _inode(self, number):
        if not 1 <= number <= self.inodes:
            raise ValueError("invalid inode")
        group, index = divmod(number - 1, self.ipg)
        descriptor = self._read((2 if self.block == 1024 else 1) * self.block + group * self.desc, self.desc)
        table = struct.unpack_from("<I", descriptor, 8)[0]
        if self.desc == 64:
            table |= struct.unpack_from("<I", descriptor, 40)[0] << 32
        return self._read(table * self.block + index * self.isize, self.isize)

    def _extents(self, node, maximum_depth=5):
        magic, entries, capacity, depth = struct.unpack_from("<HHHH", node)
        if magic != 0xF30A or depth > maximum_depth or entries > capacity or 12 + entries * 12 > len(node):
            raise ValueError("invalid extent tree")
        result = []
        for index in range(entries):
            at = 12 + index * 12
            if depth:
                _, low, high = struct.unpack_from("<IIH", node, at)
                child = self._read((low + (high << 32)) * self.block, self.block)
                result.extend(self._extents(child, depth - 1))
            else:
                logical, length, high, low = struct.unpack_from("<IHHI", node, at)
                if not length:
                    raise ValueError("empty extent")
                result.append((logical, length if length <= 32768 else length - 32768,
                               low + (high << 32), length > 32768))
        return result

    def _content(self, number, maximum, *, regular=False):
        inode = self._inode(number)
        if regular and not stat.S_ISREG(struct.unpack_from("<H", inode)[0]):
            raise ValueError("guest result must be a regular file")
        size = struct.unpack_from("<I", inode, 4)[0] + (struct.unpack_from("<I", inode, 108)[0] << 32)
        if size > maximum or not struct.unpack_from("<I", inode, 32)[0] & 0x80000:
            raise ValueError("not a small extent-backed file")
        result = bytearray(size)
        for logical, length, physical, unwritten in self._extents(inode[40:100]):
            start = logical * self.block
            count = min(length * self.block, max(0, size - start))
            if count and not unwritten:
                result[start:start + count] = self._read(physical * self.block, count)
        return bytes(result)

    def _locate(self, path):
        number = 2
        for part in Path(path).parts:
            if part == "/":
                continue
            data, offset, found = self._content(number, 1024 * 1024), 0, None
            while offset + 8 <= len(data):
                inode, length, name_length = struct.unpack_from("<IHB", data, offset)
                if length < 8 + name_length or not length or offset + length > len(data):
                    raise ValueError("incomplete directory entry")
                if inode and data[offset + 8:offset + 8 + name_length] == os.fsencode(part):
                    found = inode
                    break
                offset += length
            if found is None:
                raise KeyError(path)
            number = found
        return number

    def exists(self, path):
        """Check a directory entry without reading its contents. Propagate corrupt metadata."""
        path = Path(path)
        if path.anchor != "/" or ".." in path.parts:
            raise ValueError("expected an absolute guest path without parent references")
        try:
            self._locate(path)
        except KeyError:
            return False
        return True

    def read_file(self, path, maximum=128 * 1024):
        """Read one bounded result. Distinguish missing files from invalid metadata."""
        path = Path(path)
        if path.anchor != "/" or ".." in path.parts:
            raise ValueError("expected an absolute guest path without parent references")
        return self._content(self._locate(path), maximum, regular=True)

    def contains(self, path, marker):
        if not marker:
            raise ValueError("progress marker must not be empty")
        try:
            return marker in self.read_file(path)
        except (KeyError, OSError, ValueError, struct.error):
            return False
