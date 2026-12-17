#!/usr/bin/env python3
"""Verify WSOD on disposable FAT/ext4 image clones, including next-boot .bdl recovery.

Build first. Fault triggers are linked into temporary kernels only. Production
kernel, boot settings and source image are never modified. Each crash checks
all four CPUs halted, the committed payload and the actual recovery file.
"""
import argparse
import json
import importlib.util
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import time

from run_browser_launch_qemu import StockVM
from run_browser_qemu import read_ppm
from run_native_ext4_qemu import ROOT, ninja_command, run


class VM(StockVM):
    def healthy(self):
        assert self.process.poll() is None, 'QEMU unexpectedly exited: ' + str(self.work)


def checksum(data):
    value = 2166136261
    for byte in data:
        value = ((value ^ byte) * 16777619) & 0xffffffff
    return value


def compile_probe(work, case):
    command = ninja_command('out/special/main.o')
    command[command.index('-c') + 1] = str(ROOT / 'tests/wsod_kernel_probe.cpp')
    command[command.index('-o') + 1] = str(work / 'probe.o')
    command[command.index('-MF') + 1] = str(work / 'probe.d')
    command += ['-DWSOD_PROBE=' + str({'opcode': 0, 'no-regs': 1, 'page': 2, 'double': 3, 'early': 4, 'locked': 5}[case])]
    run(*command, cwd=ROOT)
    command = ninja_command('out/kernel.krl')
    command[command.index('-o') + 1] = str(work / 'kernel.krl')
    run(*command, '--wrap=_Z16xj380_wsod_startv', work / 'probe.o', cwd=ROOT)


def boot(image, work, timeout, crash, transport="ahci", unavailable=False, recovery_error=False):
    work.mkdir()
    vm = VM(work)
    command = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'tcg', '-cpu', 'max',
               '-m', '1024', '-smp', '4', '-bios', str(ROOT / 'OVMF.fd'), '-display', 'none',
               '-monitor', f'unix:{work}/hmp.sock,server=on,wait=off', '-no-reboot',
               '-serial', f'file:{work}/serial.log', '-nic', 'none',
               '-drive', f'if=none,id=system,format=raw,file={image},cache=writeback']
    if transport == 'ahci':
        command += ['-device', 'ahci,id=ahci', '-device', 'ide-hd,bus=ahci.0,drive=system,bootindex=0']
    elif transport == 'nvme':
        command += ['-device', 'nvme,drive=system,serial=wsodtest,bootindex=0']
    else:
        command += ['-device', 'piix3-ide,id=legacy', '-device', 'ide-hd,bus=legacy.0,drive=system,bootindex=0']
    (work / 'command.json').write_text(json.dumps(command, indent=2) + '\n')
    with (work / 'qemu.log').open('wb') as log:
        vm.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                                      cwd=ROOT, env={**os.environ, 'TMPDIR': str(work)})
        try:
            vm.wait(lambda: 'XJ380 Boot Manager' in vm.serial(), 60, 'boot-menu')
            vm.key('ret')
            marker = 'WSOD HALTED' if crash else ('WSOD recovery: invalid/incomplete' if recovery_error else 'WSOD storage armed:')
            vm.wait(lambda: marker in vm.serial() or 'WSOD_PROBE FAIL' in vm.serial(), timeout, marker.replace(' ', '-'))
            assert 'WSOD_PROBE FAIL' not in vm.serial(), vm.serial()[-6000:]
            if crash:
                assert ('persist=-19' if unavailable else 'persist=0') in vm.serial(), vm.serial()[-8000:]
                vm.screenshot('wsod')
                first = vm.monitor('info registers -a')
                time.sleep(.5)
                second = vm.monitor('info registers -a')
                (work / 'registers.txt').write_text(first + '\n--- later ---\n' + second)
                assert first.count('HLT=1') == 4, first
                assert re.findall(r'RIP=([0-9a-f]+)', first) == re.findall(r'RIP=([0-9a-f]+)', second)
                width, height, pixels = read_ppm(work / 'wsod.ppm')
                white = sum(pixels[i:i+3] == b'\xff\xff\xff' for i in range(0, len(pixels), 3))
                assert white / (width * height) > .8, 'white-screen framebuffer did not render'
                if not unavailable: assert 'WSOD_PROBE SENTINEL' in vm.serial()
            else:
                if not recovery_error: assert 'WSOD recovered:' in vm.serial(), vm.serial()[-8000:]
                if transport != 'ide':
                    vm.wait(lambda: 'Process Name: login' in vm.serial(), timeout, 'normal-login')
                vm.screenshot('recovered-system' if transport == 'ide' else 'recovered-login')
                assert 'WSOD error=' not in vm.serial()
        finally:
            if vm.process.poll() is None:
                vm.monitor('quit')
                vm.process.wait(timeout=15)
            assert vm.process.returncode == 0
    return vm.serial()


def layout(image):
    with image.open('rb') as source:
        source.seek(512)
        header = source.read(512)
        assert header[:8] == b'EFI PART'
        source.seek(struct.unpack_from('<Q', header, 72)[0] * 512)
        entries = source.read(512)
    partitions = [(entries[i:i+16].hex(), *struct.unpack_from('<QQ', entries, i+32))
                  for i in range(0, 512, 128) if any(entries[i:i+16])]
    return partitions


def extract_root(image, target):
    _, first, last = layout(image)[0]
    with image.open('rb') as source, target.open('wb') as output:
        source.seek(first * 512)
        remaining = (last - first + 1) * 512
        while remaining:
            chunk = source.read(min(4 * 1024 * 1024, remaining))
            assert chunk
            if chunk.count(0) == len(chunk): output.seek(len(chunk), 1)
            else: output.write(chunk)
            remaining -= len(chunk)
        output.truncate()
    return first * 512


def update_kernel(image, work, kernel, modules=False):
    parts = layout(image)
    is_ext4 = parts[0][0] == 'af3dc60f838472478e793d69d8477de4'
    esp = next(p for p in parts if p[0] == '28732ac11ff8d211ba4b00a0c93ec93b')
    volume = str(image) + '@@' + str(esp[1] * 512)
    files = [(kernel, '/system/kernel.krl')]
    if modules:
        files += [(p, '/system/mod/' + p.name) for p in sorted((ROOT / 'out').glob('*.sys'))]
    if not is_ext4:
        for source, destination in files: run('mcopy', '-o', '-i', volume, source, '::' + destination)
        return
    root = work / 'edit-root.img'
    offset = extract_root(image, root)
    for source, destination in files:
        for command in ('rm ' + destination, 'write ' + str(source) + ' ' + destination):
            subprocess.run(['debugfs', '-w', '-R', command, str(root)], check=True, capture_output=True)
        actual = subprocess.check_output(['debugfs', '-R', 'cat ' + destination, str(root)], stderr=subprocess.DEVNULL)
        assert actual == source.read_bytes(), destination
    # Update both copies and the authenticated descriptor, retaining disk,
    # partition and filesystem UUIDs from this disposable image.
    spec = importlib.util.spec_from_file_location('wsod_images', ROOT / 'OpenXJ380/tools/make_disk_image.py')
    images = importlib.util.module_from_spec(spec)
    import sys
    sys.modules[spec.name] = images
    spec.loader.exec_module(images)
    descriptor = work / 'root_binding.bin'
    run('mcopy', '-o', '-i', volume, '::/' + images.ROOT_BINDING_PATH, descriptor)
    binding = images.parse_root_binding(descriptor.read_bytes())
    size, crc = images.file_fingerprint(kernel)
    descriptor.write_bytes(images.root_binding(binding['disk_guid'], binding['root_guid'], binding['esp_guid'],
                                               binding['filesystem_uuid'], size, crc))
    images.copy_partition(root, image, offset)
    root.unlink()
    run('mcopy', '-o', '-i', volume, kernel, '::/system/kernel.krl')
    run('mcopy', '-o', '-i', volume, descriptor, '::/' + images.ROOT_BINDING_PATH)


def extract_file(image, guest, output):
    parts = layout(image)
    if parts[0][0] == 'af3dc60f838472478e793d69d8477de4':
        root = output.with_suffix('.root.img')
        extract_root(image, root)
        run('debugfs', '-R', 'dump ' + guest + ' ' + str(output), root,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        root.unlink()
    else:
        volume = str(image) + '@@' + str(parts[0][1] * 512)
        run('mcopy', '-o', '-i', volume, '::' + guest, output)


def scenario(work, source, case, timeout, transport, isolate_storage=False):
    work.mkdir()
    compile_probe(work, case)
    image = work / 'system.img'
    run('cp', '--reflink=auto', '--sparse=always', '--', source, image)
    update_kernel(image, work, work / 'kernel.krl', modules=True)
    if isolate_storage:
        assert transport == 'ide' and layout(image)[0][0] != 'af3dc60f838472478e793d69d8477de4'
        # Only this fixture omits the optional graphics module: the PIO
        # writer's idle-path test must not race an unrelated font read. The
        # product WSOD renderer is built into the kernel and still renders.
        volume = str(image) + '@@' + str(layout(image)[0][1] * 512)
        run('mdel', '-i', volume, '::/system/mod/graphics.sys')
    content = boot(image, work / 'crash', timeout, True, transport, case == 'early')
    if case == 'early':
        assert 'error=QEMU_EARLY' in content and 'storage_armed=0' in content and 'all_cpus_stopped=1' in content
        return {'case': case, 'transport': transport, 'result': 'PASS', 'truthful_storage_failure': True,
                'all_cpus_halted': True, 'work': str(work)}
    extract_file(image, '/system/wsod/.pending', work / 'pending.bin')
    pending = (work / 'pending.bin').read_bytes()
    magic, version, size, crc, stamp = struct.unpack_from('<16sIII15s', pending)
    assert magic.rstrip(b'\0') == b'XJ380-WSOD-v1' and version == 1 and 0 < size <= 256 * 1024
    payload = pending[512:512+size]
    assert checksum(payload) == crc
    report = payload.decode('utf-8')
    expected = {'opcode': 'UNDEFINED_OPCODE', 'no-regs': 'QEMU_NO_REGS', 'page': 'PAGE_FAULT', 'double': 'DOUBLE_FAULT', 'locked': 'QEMU_LOCKED'}[case]
    assert 'error=' + expected in report, report[:3000]
    assert report.count('[CPU ') == 4 and 'all_cpus_stopped=1' in report
    assert 'WSOD_PROBE SENTINEL' in report and 'process=' in report
    assert 'thread=WSOD_PROBE' in report
    if case == 'opcode':
        assert 'rax=0x1122334455667788' in report and 'r15=0x123456789abcdef0' in report
    if case == 'page':
        assert 'cr2=0x0000000012345000' in report
    if case == 'no-regs':
        assert 'exception_registers=unavailable (no-register hook)' in report
    if case == 'double':
        assert 'rsp=0x0000000000000000' in report
    stamp = stamp.rstrip(b'\0').decode()
    (work / 'expected.bdl').write_bytes(payload)
    # Boot the byte-identical production kernel, without a fault trigger.
    update_kernel(image, work, ROOT / 'out/kernel.krl')
    boot(image, work / 'recover', timeout, False, transport)
    extract_file(image, f'/system/wsod/SB{stamp}.bdl', work / 'recovered.bdl')
    assert (work / 'recovered.bdl').read_bytes() == payload
    extract_file(image, '/system/wsod/.pending', work / 'pending-after.bin')
    assert (work / 'pending-after.bin').read_bytes()[:512] == bytes(512)
    return {'case': case, 'transport': transport, 'isolated_storage': isolate_storage, 'result': 'PASS', 'bytes': size, 'stamp': stamp, 'all_cpus_halted': True,
            'payload_matches_recovered_file': True, 'work': str(work)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, default=ROOT / 'XJ380.img')
    parser.add_argument('--cases', nargs='+', choices=('opcode', 'no-regs', 'page', 'double', 'early', 'locked'),
                        default=['opcode', 'no-regs', 'page', 'double'])
    parser.add_argument('--transport', choices=('ahci', 'nvme', 'ide'), default='ahci')
    parser.add_argument('--isolate-storage', action='store_true', help='FAT/IDE fixture: omit optional graphics module to test the idle PIO writer')
    parser.add_argument('--timeout', type=float, default=120)
    args = parser.parse_args()
    source = args.image.resolve(strict=True)
    before = (source.stat().st_size, source.stat().st_mtime_ns)
    work = Path(tempfile.mkdtemp(prefix='xj380-wsod-qemu-'))
    print('WSOD QEMU workspace:', work, flush=True)
    results = []
    try:
        for case in args.cases:
            result = scenario(work / case, source, case, args.timeout, args.transport, args.isolate_storage)
            results.append(result)
            print(json.dumps(result), flush=True)
    finally:
        assert before == (source.stat().st_size, source.stat().st_mtime_ns), 'source image changed'
        (work / 'result.json').write_text(json.dumps(results, indent=2) + '\n')
    print('WSOD QEMU PASS:', ', '.join(args.cases), flush=True)


if __name__ == '__main__':
    main()
