#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the resident UEFI package budget before creating an installer ISO.

The format supports larger archives than the boot path. Read the boot/kernel
handoff header rather than maintaining a second, potentially divergent limit.
The root's PAK1 record lengths are also checked against its bounded RAM profile;
the kernel still performs complete namespace, metadata and payload validation.
"""
import argparse
from pathlib import Path
import re
import struct
import sys


LIMITS_HEADER = Path(__file__).resolve().parents[1] / "include/efi/installer_handoff.h"
ROOT_LIMITS_HEADER = Path(__file__).resolve().parents[1] / "include/installer/root_limits.h"
FAT32_FILE_MAX = (1 << 32) - 1


def read_limits(header=LIMITS_HEADER):
    source = Path(header).read_text(encoding="utf-8")
    limits = []
    for name in ("XJ_INSTALLER_PACKAGE_MAX", "XJ_INSTALLER_PACKAGES_MAX"):
        match = re.search(r"^#define\s+" + name + r"\s+([0-9]+)ULL\s*$", source, re.M)
        if not match or not int(match[1]):
            raise ValueError(f"cannot read {name} as a positive decimal byte limit from {header}")
        limits.append(int(match[1]))
    return tuple(limits)


def read_root_limits(header=ROOT_LIMITS_HEADER):
    source = Path(header).read_text(encoding="utf-8")
    values = []
    for name in ("XJ_INSTALLER_ROOT_MAX_ENTRIES", "XJ_INSTALLER_ROOT_MEMORY_MAX",
                 "XJ_INSTALLER_ROOT_ENTRY_OVERHEAD", "XJ_INSTALLER_ROOT_BASE_OVERHEAD"):
        match = re.search(r"^#define\s+" + name + r"\s+([0-9]+)ULL\s*$", source, re.M)
        if not match or not int(match[1]):
            raise ValueError(f"cannot read {name} as a positive decimal limit from {header}")
        values.append(int(match[1]))
    return tuple(values)


def check_root_memory_budget(path, header=ROOT_LIMITS_HEADER):
    """Inspect bounded PAK1 metadata without reading/allocating its file payloads."""
    path = Path(path)
    max_entries, maximum, per_entry, base = read_root_limits(header)
    size = path.stat().st_size
    with path.open("rb") as stream:
        raw = stream.read(16)
        if len(raw) != 16 or raw[:8] != b"XJPAK10\0":
            raise ValueError(f"invalid installer RAM root header: {path}; expected PAK1")
        count = struct.unpack_from("<Q", raw, 8)[0]
        entries = count + 1  # PAK1 has an implicit root inode, matching the kernel.
        if entries > max_entries:
            raise ValueError(f"installer root entry limit exceeded: {path}: {entries}; limit is {max_entries}")
        if count > (size - 16) // 17:
            raise ValueError(f"truncated installer root records: {path}")
        data_bytes = 0
        for index in range(count):
            record = stream.read(16)
            if len(record) != 16:
                raise ValueError(f"truncated installer root record {index}: {path}")
            path_bytes, kind, mode, payload_bytes = struct.unpack("<HHIQ", record)
            if (not 1 <= path_bytes <= 511 or kind not in (1, 2) or mode & ~0o7777 or
                    kind == 2 and payload_bytes):
                raise ValueError(f"invalid installer root record {index}: {path}")
            if path_bytes + payload_bytes > size - stream.tell():
                raise ValueError(f"truncated installer root payload {index}: {path}")
            stream.seek(path_bytes + payload_bytes, 1)
            if kind == 1:
                data_bytes += payload_bytes
        if stream.tell() != size:
            raise ValueError(f"trailing installer root bytes: {path}")
    required = base + entries * per_entry + data_bytes
    if required > maximum:
        raise ValueError(f"installer root memory budget exceeded: {path}: data={data_bytes} bytes, "
                         f"inodes={entries}, estimated={required} bytes; kernel limit is {maximum} bytes")
    return entries, data_bytes, required


def check_payloads(root, system, header=LIMITS_HEADER):
    maximum, combined_maximum = read_limits(header)
    paths = (Path(root), Path(system))
    sizes = []
    for path in paths:
        if not path.is_file():
            raise ValueError(f"missing installer package: {path}")
        size = path.stat().st_size
        if not size:
            raise ValueError(f"empty installer package: {path} (0 bytes)")
        if size > maximum:
            raise ValueError(f"installer package too large: {path}: {size} bytes; "
                             f"loader per-package limit is {maximum} bytes")
        if size > FAT32_FILE_MAX:
            raise ValueError(f"installer package exceeds FAT32 single-file limit: {path}: {size} bytes; "
                             f"boot image limit is {FAT32_FILE_MAX} bytes (4 GiB - 1)")
        sizes.append(size)
    total = sum(sizes)
    if total > combined_maximum:
        raise ValueError(f"installer packages total {total} bytes; "
                         f"loader combined limit is {combined_maximum} bytes "
                         f"({paths[0]}: {sizes[0]}, {paths[1]}: {sizes[1]})")
    for index, path in enumerate(paths):
        with path.open("rb") as stream:
            magic = stream.read(8)
        if magic == b"XJPAK10\0":
            minimum = 16
        elif index == 1 and magic == b"XJPAK20\0":
            minimum = 64
        elif index == 1 and magic == b"XJDUAL01":
            minimum = 64
            with path.open("rb") as stream:
                header_bytes = stream.read(64)
                if len(header_bytes) != 64:
                    raise ValueError(f"truncated dual payload header: {path}")
                _, version, offset, ext4_bytes, fat_offset, fat_bytes, reserved = \
                    struct.unpack("<8sQQQQQ16s", header_bytes)
                if (version != 1 or offset != 64 or ext4_bytes < 64 or fat_bytes < 16 or
                        fat_offset != 64 + ext4_bytes or fat_offset + fat_bytes != sizes[index] or any(reserved)):
                    raise ValueError(f"invalid dual payload spans: {path}")
                if stream.read(8) != b"XJPAK20\0":
                    raise ValueError(f"dual ext4 payload is not PAK2: {path}")
                stream.seek(fat_offset)
                if stream.read(8) != b"XJPAK10\0":
                    raise ValueError(f"dual FAT32 payload is not PAK1: {path}")
        else:
            expected = "PAK1" if index == 0 else "PAK1, PAK2 or dual payload"
            raise ValueError(f"unsupported installer package header: {path}; expected {expected}")
        if sizes[index] < minimum:
            raise ValueError(f"truncated installer package header: {path}: {sizes[index]} bytes; "
                             f"expected at least {minimum}")
    check_root_memory_budget(paths[0])
    return tuple(sizes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("installer_root", type=Path)
    parser.add_argument("system_payload", type=Path)
    parser.add_argument("--wine", nargs=4, type=Path, metavar=("BOOT_ROOT", "ISO_OUTPUT", "ISO_ROOT", "INDEX"),
                        help="validate the Wine desktop and prepare its file-addressed stream index")
    parser.add_argument("--complete", action="store_true",
                        help="use the fixed complete installer output with --wine")
    args = parser.parse_args()
    if args.complete and not args.wine:
        parser.error("--complete requires --wine")
    try:
        root_bytes, system_bytes = check_payloads(args.installer_root, args.system_payload)
        if args.wine:
            try:
                from tools import wine_installer
            except ModuleNotFoundError:
                import wine_installer
            wine_installer.prepare(args.system_payload, *args.wine, complete=args.complete)
    except (OSError, ValueError, RuntimeError) as error:
        print(f"installer ISO preflight failed: {error}", file=sys.stderr)
        return 1
    print(f"Installer payload preflight: root={root_bytes} bytes, system={system_bytes} bytes, "
          f"total={root_bytes + system_bytes} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
