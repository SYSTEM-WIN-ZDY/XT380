#!/usr/bin/env python3
"""Build a temporary fallback probe against standalone OpenXJ380 and boot it."""
import importlib.util
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from run_wsod_qemu import ROOT, VM, run


def main():
    work = Path(tempfile.mkdtemp(prefix='openxj380-wsod-qemu-'))
    print('Standalone WSOD QEMU workspace:', work, flush=True)
    provider = ROOT / 'OpenXJ380'
    def command(target):
        text = subprocess.check_output([str(ROOT / 'ninja'), '-C', str(provider), '-f', 'build.ninja',
                                        '-t', 'commands', target], text=True)
        return shlex.split(text.strip().splitlines()[-1].rsplit(' && ', 1)[-1])
    compile = command('out/kernel/main.o')
    compile[compile.index('-c') + 1] = str(ROOT / 'tests/wsod_standalone_probe.cpp')
    compile[compile.index('-o') + 1] = str(work / 'probe.o')
    compile[compile.index('-MF') + 1] = str(work / 'probe.d')
    run(*compile, cwd=provider)
    link = command('out/kernel.krl')
    link[link.index('-o') + 1] = str(work / 'kernel.krl')
    run(*link, '--wrap=_Z20serial_runtime_startv', work / 'probe.o', cwd=provider)
    symbols = subprocess.check_output(['nm', str(work / 'kernel.krl')], text=True)
    assert 'process_wsod' not in symbols and 'xj380_wsod' not in symbols
    stage = work / 'root'
    for directory in ('EFI/BOOT', 'system/mod', 'apps/system/shell', 'dev', 'proc', 'tmp', 'config'):
        (stage / directory).mkdir(parents=True, exist_ok=True)
    for source, target in ((provider / 'out/BOOTX64.efi', 'EFI/BOOT/BOOTX64.EFI'),
                           (work / 'kernel.krl', 'system/kernel.krl'),
                           (provider / 'out/shell.elf', 'apps/system/shell/shell.elf')):
        shutil.copy2(source, stage / target)
    (stage / 'system/activept.cfk').write_bytes(b'OpenXJ380 test root marker\n')
    spec = importlib.util.spec_from_file_location('standalone_images', provider / 'tools/make_disk_image.py')
    images = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = images
    spec.loader.exec_module(images)
    image = work / 'standalone.img'
    images.build_image(stage, image, filesystem='fat32')
    vm = VM(work)
    command = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'tcg', '-cpu', 'max', '-m', '512', '-smp', '4',
               '-bios', str(ROOT / 'OVMF.fd'), '-display', 'none', '-no-reboot',
               '-monitor', f'unix:{work}/hmp.sock,server=on,wait=off', '-serial', f'file:{work}/serial.log',
               '-nic', 'none', '-drive', f'if=none,id=system,format=raw,file={image}',
               '-device', 'ahci,id=ahci', '-device', 'ide-hd,bus=ahci.0,drive=system,bootindex=0']
    with (work / 'qemu.log').open('wb') as output:
        vm.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=output, stderr=output,
                                      cwd=ROOT, env={**os.environ, 'TMPDIR': str(work)})
        try:
            vm.wait(lambda: 'XJ380 Boot Manager' in vm.serial(), 60, 'boot-menu')
            vm.key('ret')
            vm.wait(lambda: 'OpenXJ380 fatal: QEMU_STANDALONE (no exception frame)' in vm.serial(), 90, 'fallback')
            time.sleep(.3)
            registers = vm.monitor('info registers -a')
            (work / 'registers.txt').write_text(registers)
            assert registers.count('HLT=1') == 4, registers
            vm.screenshot('standalone-fallback')
        finally:
            if vm.process.poll() is None:
                vm.monitor('quit')
                vm.process.wait(timeout=10)
            assert vm.process.returncode == 0
    result = {'result': 'PASS', 'no_product_dependency': True, 'all_cpus_halted': True, 'work': str(work)}
    (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result), flush=True)


if __name__ == '__main__': main()
