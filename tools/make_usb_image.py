#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Create a bound, persistent dual-FAT32 USB image from the normal system stage.

Only regular image files are written. The existing FAT image builder formats
and populates the system; this adapter adds a separate ESP and a version-2
root binding. No USB device or internal disk is selected by this host tool.
"""
import argparse
import importlib.util
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from tools.build_guard import require_unlocked

spec = importlib.util.spec_from_file_location('usb_disk_images', ROOT / 'OpenXJ380/tools/make_disk_image.py')
images = importlib.util.module_from_spec(spec)
spec.loader.exec_module(images)


def gpt(path):
    with path.open('rb') as stream:
        stream.seek(512)
        header = stream.read(512)
        length, checksum = struct.unpack_from('<II', header, 12)
        assert header[:8] == b'EFI PART' and 92 <= length <= 512
        sealed = bytearray(header[:length])
        sealed[16:20] = bytes(4)
        assert zlib.crc32(sealed) == checksum
        location, count, stride, checksum = struct.unpack_from('<QIII', header, 72)
        assert 1 <= count <= 128 and 128 <= stride <= 512
        stream.seek(location * 512)
        table = stream.read(count * stride)
        assert zlib.crc32(table) == checksum
    partitions = []
    for index in range(count):
        entry = table[index * stride:(index + 1) * stride]
        if any(entry[:16]):
            first, last = struct.unpack_from('<QQ', entry, 32)
            partitions.append({'number': index + 1, 'type': uuid.UUID(bytes_le=entry[:16]),
                               'guid': uuid.UUID(bytes_le=entry[16:32]), 'first': first, 'last': last})
    return uuid.UUID(bytes_le=header[56:72]), partitions


def fat_binding(disk, root, esp, serial, kernel_bytes, kernel_crc):
    if len({disk, root, esp}) != 3 or not all(value.int for value in (disk, root, esp)) or not serial or not kernel_bytes:
        raise ValueError('invalid FAT32 USB root identity')
    prefix = struct.pack('<8sII16s16s16s16sQI', b'XJROOT01', 2, 96,
                         disk.bytes_le, root.bytes_le, esp.bytes_le, struct.pack('<I', serial) + bytes(12),
                         kernel_bytes, kernel_crc)
    result = prefix + struct.pack('<I', images.crc32c(prefix))
    images.parse_root_binding(result)
    return result


def automatic_system_mib(root, work, spare_mib):
    """Probe FAT geometry and reserve space after actual staged allocations."""
    usage = images.staged_usage(root, 'fat32')
    reserve = (spare_mib + 1) * images.MIB  # Include the relocated EFI directory.
    capacity = max(128, (usage.content_bytes + reserve + images.MIB - 1) // images.MIB)
    probe = work / 'size-probe.fat'
    while True:
        images.create_file(probe, capacity * images.MIB)
        images.run(['mkfs.vfat', '-F', '32', '-S', '512', str(probe)])
        images.verify_fat32(probe)
        with probe.open('rb') as stream:
            boot = stream.read(512)
        unit = boot[13] * 512
        metadata = struct.unpack_from('<H', boot, 14)[0] + boot[16] * struct.unpack_from('<I', boot, 36)[0]
        clusters = (struct.unpack_from('<I', boot, 32)[0] - metadata) // boot[13]
        available = clusters * unit - usage.allocated_bytes(unit)
        if available >= reserve:
            probe.unlink()
            return capacity
        capacity += max(1, (reserve - available + images.MIB - 1) // images.MIB)


def build(root, destination, size_mib=None, esp_mib=64, spare_mib=128):
    require_unlocked(ROOT)
    root, destination = root.resolve(), destination.absolute()
    if destination.is_symlink() or (destination.exists() and not destination.is_file()):
        raise ValueError('USB output must be a regular image file')
    if destination.is_relative_to(root):
        raise ValueError('USB output must be outside the staging tree')
    if esp_mib < 64 or (size_mib is not None and size_mib < esp_mib + 130):
        raise ValueError('USB image needs a 64 MiB ESP and at least 128 MiB system partition')
    if spare_mib < 32:
        raise ValueError('automatic USB images need at least 32 MiB writable reserve')
    for name in ('sgdisk', 'mkfs.vfat', 'mcopy', 'mmd', 'mdel', 'mlabel', 'mtype'):
        if not shutil.which(name):
            raise ValueError('missing host image tool: ' + name)
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.' + destination.name + '-', dir=destination.parent) as folder:
        work = Path(folder)
        if size_mib is None:
            size_mib = automatic_system_mib(root, work, spare_mib) + esp_mib + 3
        disk = work / 'usb.img'
        # Reuse the reviewed FAT population path, including allocation bounds
        # and the single-file limit. Reserve space for the independent ESP.
        images.build_image(root, disk, filesystem='fat32', size_mib=size_mib - esp_mib - 1)
        with disk.open('r+b') as stream:
            stream.truncate(size_mib * images.MIB)
        esp_first = (size_mib - esp_mib - 1) * 2048
        esp_last = (size_mib - 1) * 2048 - 1
        images.run(['sgdisk', '--move-second-header', '--typecode=1:0700', '--change-name=1:XJ380',
                    f'--new=2:{esp_first}:{esp_last}', '--typecode=2:ef00', '--change-name=2:ESP', str(disk)])
        disk_guid, partitions = gpt(disk)
        assert len(partitions) == 2
        system, esp = partitions
        assert system['type'] == uuid.UUID('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7')
        assert esp['type'] == images.ESP_TYPE_GUID and system['last'] < esp['first']
        volume = str(disk) + '@@' + str(system['first'] * 512)
        images.run(['mlabel', '-i', volume, '::XJ380USB'])
        # The data root is Windows-visible, but must not offer another default
        # EFI entry that could bypass its bound ESP when both FAT volumes exist.
        # Existing native stages may already contain this directory. The copy
        # below still fails if directory creation actually failed.
        subprocess.run(['mmd', '-D', 's', '-i', volume, '::/system/boot'],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
        images.run(['mcopy', '-o', '-i', volume, str(root / 'EFI/BOOT/BOOTX64.EFI'), '::/system/boot/BOOTX64.EFI'])
        images.run(['mdel', '-i', volume, '::/EFI/BOOT/BOOTX64.EFI'])
        with disk.open('rb') as stream:
            stream.seek(system['first'] * 512 + 67)
            serial, = struct.unpack('<I', stream.read(4))
        kernel_bytes, kernel_crc = images.file_fingerprint(root / 'system/kernel.krl')
        binding = fat_binding(disk_guid, system['guid'], esp['guid'], serial, kernel_bytes, kernel_crc)
        stage = work / 'esp-stage'
        for relative in images.ESP_BOOT_FILES:
            target = stage / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(root / relative, target)
        descriptor = stage / images.ROOT_BINDING_PATH
        descriptor.parent.mkdir(parents=True, exist_ok=True)
        descriptor.write_bytes(binding)
        esp_image = work / 'esp.img'
        images.create_file(esp_image, esp_mib * images.MIB)
        images.run(['mkfs.vfat', '-F', '32', '-S', '512', '-n', 'XJ380EFI', str(esp_image)])
        images.run(['mcopy', '-o', '-s', '-i', str(esp_image), *map(str, sorted(stage.iterdir())), '::'])
        images.copy_partition(esp_image, disk, esp['first'] * 512)
        esp_volume = str(disk) + '@@' + str(esp['first'] * 512)
        readback = subprocess.check_output(['mtype', '-i', esp_volume, '::/' + images.ROOT_BINDING_PATH])
        assert readback == binding
        images.run(['sgdisk', '--verify', str(disk)])
        with disk.open('r+b') as stream:
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(disk, destination)
    print('Created persistent dual-FAT32 USB:', destination, flush=True)
    print('Windows data volume: XJ380USB; logs: var/log/xj380/serial-current.log', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, required=True)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--size-mib', default='auto', help='auto or an explicit total size in MiB')
    parser.add_argument('--esp-mib', type=int, default=64)
    parser.add_argument('--spare-mib', type=int, default=128)
    args = parser.parse_args()
    size = None if args.size_mib == 'auto' else int(args.size_mib)
    build(args.root, args.image, size, args.esp_mib, args.spare_mib)


if __name__ == '__main__':
    main()
