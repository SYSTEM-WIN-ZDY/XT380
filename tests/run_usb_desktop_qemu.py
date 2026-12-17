# SPDX-License-Identifier: Apache-2.0
"""Two ordinary desktop boots from a persistent FAT USB clone on larger media.

The shipped image is immutable. A writable internal marker disk is present to
detect wrong-root writes; no installer or test kernel is loaded. GUI input
creates a disposable account, logs in again and opens the normal file manager.
VMs stop via QMP quit after logging; this is not a clean guest-shutdown test.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import subprocess
import sys
import time

from run_bound_root_qemu import marker_disk
from run_browser_qemu import ppm_to_png, read_ppm

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from tools.build_guard import require_unlocked
from tools.make_usb_image import gpt


def digest(path):
    result = hashlib.sha256()
    with path.open('rb') as stream:
        for data in iter(lambda: stream.read(1 << 20), b''):
            result.update(data)
    return result.hexdigest()


class USBDesktop:
    def __init__(self, folder, disk, internal, firmware_code, firmware_vars, generic_platform=False,
                 *, extra_devices=()):
        folder.mkdir()
        self.folder = folder
        self.serial = folder / 'serial.log'
        self.socket = None
        self.reader = None
        command = [
            'qemu-system-x86_64', '-machine', 'q35,x-oem-id=INTEL' if generic_platform else 'q35',
            '-cpu', 'max', '-m', '2048', '-smp', '4',
            '-drive', 'if=pflash,format=raw,readonly=on,file=' + str(firmware_code),
            '-drive', 'if=pflash,format=raw,file=' + str(firmware_vars),
            '-display', 'none', '-vga', 'std', '-nic', 'none', '-no-reboot',
            '-qmp', 'unix:' + str(folder / 'qmp') + ',server=on,wait=off',
            '-serial', 'file:' + str(self.serial), '-device', 'qemu-xhci,id=bootusb',
            '-drive', 'if=none,id=portable,format=raw,cache=writeback,file=' + str(disk),
            '-device', 'usb-storage,id=portable-usb,bus=bootusb.0,drive=portable,bootindex=0',
            '-device', 'ahci,id=internalbus',
            '-drive', 'if=none,id=internal,format=raw,cache=writeback,file=' + str(internal),
            '-device', 'ide-hd,bus=internalbus.0,drive=internal,bootindex=1',
        ]
        for device in extra_devices:
            command.extend(('-device', device))
        (folder / 'command.json').write_text(json.dumps(command, indent=2) + '\n')
        with (folder / 'qemu.log').open('wb') as output:
            self.process = subprocess.Popen(command, stdout=output, stderr=output,
                                            env={**os.environ, 'TMPDIR': str(folder)})
        (folder / 'pid').write_text(str(self.process.pid) + '\n')

    def qmp(self, command, args=None):
        request = {'execute': command}
        if args:
            request['arguments'] = args
        self.socket.sendall(json.dumps(request).encode() + b'\r\n')
        while True:
            raw = self.reader.readline()
            assert raw, 'QMP closed'
            result = json.loads(raw)
            if 'return' in result:
                return result['return']
            assert 'error' not in result, result

    def monitor(self, command):
        return self.qmp('human-monitor-command', {'command-line': command})

    def log(self):
        text = self.serial.read_text(errors='replace') if self.serial.exists() else ''
        assert 'Page fault virtual address (cr2)' not in text
        assert 'Bound root refused' not in text and 'ROOT_BINDING_INVALID' not in text
        assert 'Installer kernel found.' not in text
        return text

    def wait(self, predicate, timeout, message):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline and self.process.poll() is None:
            if predicate():
                return
            time.sleep(.1)
        raise AssertionError(message + '\n' + self.log()[-5000:])

    def connect(self):
        self.wait(lambda: (self.folder / 'qmp').exists(), 20, 'QMP startup')
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.settimeout(15)
        self.socket.connect(str(self.folder / 'qmp'))
        self.reader = self.socket.makefile('rb')
        assert 'QMP' in json.loads(self.reader.readline())
        self.qmp('qmp_capabilities')

    def boot(self):
        self.connect()
        self.wait_login()

    def wait_login(self):
        began = time.monotonic()
        entered = False
        def ready():
            nonlocal entered
            if not entered and time.monotonic() - began > 8:
                self.monitor('sendkey ret')
                entered = True
            log = self.log()
            return ('Mount bound FAT32 root OK' in log and
                    'Creating User Process. Process Name: login' in log)
        self.wait(ready, 240, 'USB FAT32 root and ordinary login')
        time.sleep(3)

    def type(self, text):
        for char in text:
            self.monitor('sendkey ' + char)
            time.sleep(.12)

    def screenshot(self, name):
        path = self.folder / (name + '.ppm')
        self.qmp('screendump', {'filename': str(path)})
        ppm_to_png(path, path.with_suffix('.png'))
        width, height, _ = read_ppm(path)
        return width, height

    def wait_painted(self, name, desktop=False):
        last = 0
        path = self.folder / (name + '.ppm')

        def painted():
            nonlocal last
            if time.monotonic() - last < 1:
                return False
            last = time.monotonic()
            self.qmp('screendump', {'filename': str(path)})
            width, height, pixels = read_ppm(path)
            if desktop:
                # The pristine account's default wallpaper must be visible,
                # beyond the initially empty desktop sheet and debug overlay.
                xs, ys = range(width // 3, width * 2 // 3, 8), range(100, height // 2, 8)
            else:
                # Exclude the frame/title: a white, newly created client is
                # not evidence that the normal file-manager UI has painted.
                xs, ys = range(75, min(width, 680), 4), range(65, min(height, 450), 4)
            samples = [pixels[(y * width + x) * 3:(y * width + x) * 3 + 3] for y in ys for x in xs]
            # Wallpaper visible behind an app that has not created its window
            # is also colorful. Require the product toolbar's flat gray too.
            return len(set(samples)) > 32 and (desktop or samples.count(b'\xea\xea\xea') >= 16)

        self.wait(painted, 120, name + ' product content painted')
        ppm_to_png(path, path.with_suffix('.png'))
        return read_ppm(path)[:2]

    def desktop(self, first):
        name = 'first-account' if first else 'ordinary-login'
        path = self.folder / (name + '.ppm')
        last = 0

        def form_ready():
            nonlocal last
            if time.monotonic() - last < 1:
                return False
            last = time.monotonic()
            self.qmp('screendump', {'filename': str(path)})
            width, _, pixels = read_ppm(path)
            # Both forms have a white input interior here. Waiting for it
            # avoids sending keys to a still-unpainted login window on TCG.
            top = 145 if first else 177
            return sum(pixels[(y * width + x) * 3:(y * width + x) * 3 + 3] == b'\xff\xff\xff'
                       for y in range(top, top + 10, 2) for x in range(250, 400, 4)) > 100

        self.wait(form_ready, 120, 'normal login form painted')
        ppm_to_png(path, path.with_suffix('.png'))
        if first:
            self.type('usbtester')
            self.monitor('sendkey tab')
            time.sleep(.12)
            self.type('usbtest123')
            self.monitor('sendkey tab')
            time.sleep(.12)
        self.type('usbtest123')
        self.monitor('sendkey ret')
        self.wait(lambda: re.search(r'graphics: desktop launch pid=[0-9]+', self.log()) and
                  re.search(r'graphics: dock launch attempt=[0-9]+ pid=[0-9]+', self.log()),
                  120, 'authenticated desktop and dock')
        width, height = self.wait_painted('desktop', desktop=True)
        # Ordinary dock Files action, using the product layout and relative PS/2 input.
        self.monitor('mouse_button 0')
        for _ in range(32):
            self.monitor('mouse_move -100 -100')
            time.sleep(.01)
        x, y = width * 3 // 16 + 48, 12
        while x or y:
            dx, dy = min(32, x), min(32, y)
            self.monitor(f'mouse_move {dx} {dy}')
            x, y = x - dx, y - dy
            time.sleep(.02)
        self.monitor('mouse_button 1')
        time.sleep(.1)
        self.monitor('mouse_button 0')
        self.wait(lambda: 'Creating User Process. Process Name: fmanager' in self.log(), 60, 'ordinary Files action')
        self.wait_painted('file-manager')
        self.wait(lambda: 'serial log: capture file=/var/log/xj380/serial-current.log' in self.log(),
                  20, 'persistent USB serial log')
        assert 'graphics: desktop window startup timed out' not in self.log()
        assert 'graphics: dock window startup timed out' not in self.log()
        time.sleep(2)

    def close(self):
        if self.process.poll() is None:
            try:
                if self.socket:
                    self.qmp('quit')
                else:
                    self.process.terminate()
                self.process.wait(timeout=15)
            except (OSError, AssertionError, subprocess.TimeoutExpired):
                self.process.kill()
                self.process.wait(timeout=10)
        if self.reader:
            self.reader.close()
        if self.socket:
            self.socket.close()


def main():
    def interrupted(signum, frame):
        raise InterruptedError('host signal ' + str(signum))
    signal.signal(signal.SIGTERM, interrupted)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--binaries', type=Path, required=True)
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--firmware-code', type=Path, default=Path('/usr/share/OVMF/OVMF_CODE_4M.fd'))
    parser.add_argument('--firmware-vars', type=Path, default=Path('/usr/share/OVMF/OVMF_VARS_4M.fd'))
    parser.add_argument('--generic-platform', action='store_true',
                        help='Use a non-BOCHS ACPI OEM ID, exercising the generic storage path')
    args = parser.parse_args()
    require_unlocked(ROOT)
    image, binaries, work = args.image.resolve(), args.binaries.resolve(), args.artifact_dir.resolve()
    assert work.parent == Path('/var/tmp') or work.is_relative_to(Path('/var/tmp'))
    work.mkdir(mode=0o700, exist_ok=False)
    initial = digest(image)
    disk = work / 'portable-8GiB.img'
    subprocess.run(['cp', '--reflink=auto', '--sparse=always', str(image), str(disk)], check=True)
    with disk.open('r+b') as stream:
        stream.truncate(8192 * 1024 * 1024)
    internal = marker_disk(work, binaries / 'kernel.krl')
    internal_hash = digest(internal)
    # Pflash NVRAM avoids OVMF's file-backed NvVars fallback writing to an
    # arbitrary FAT volume; the writable internal disk remains a real decoy.
    firmware_vars = work / 'firmware-vars.fd'
    shutil.copyfile(args.firmware_vars, firmware_vars)
    _, (system, esp) = gpt(image)
    volume = str(disk) + '@@' + str(system['first'] * 512)
    report = {'status': 'RUNNING', 'image_sha256': initial, 'physical_usb_bytes': disk.stat().st_size,
              'generic_storage_path': args.generic_platform,
              'iso_attached': False, 'host_gpt_repair': False, 'boots': [],
              'termination': 'QMP quit after persistent writes; no clean guest-shutdown claim'}
    try:
        for index in range(2):
            folder = work / ('boot-' + str(index + 1))
            vm = USBDesktop(folder, disk, internal, args.firmware_code.resolve(), firmware_vars, args.generic_platform)
            try:
                vm.boot()
                if args.generic_platform:
                    assert 'VM hint: generic/VMware/real hardware' in vm.log()
                vm.desktop(first=index == 0)
            finally:
                vm.close()
            def log(name):
                return subprocess.check_output(['mtype', '-i', volume, '::/var/log/xj380/' + name])
            current = log('serial-current.log')
            assert b'BOOT: vfs_init' in current and b'gpu desktop:' in current
            (folder / 'serial-current.log').write_bytes(current)
            row = {'ordinary_desktop': True, 'file_manager': True, 'product_content_painted': True,
                   'current_bytes': len(current),
                   'current_sha256': hashlib.sha256(current).hexdigest()}
            if index:
                previous = log('serial-previous.log')
                (folder / 'serial-previous.log').write_bytes(previous)
                assert hashlib.sha256(previous).hexdigest() == report['boots'][-1]['current_sha256']
                row['previous_boot_identical'] = True
            report['boots'].append(row)
            (work / 'result.json').write_text(json.dumps(report, indent=2) + '\n')
        report['status'] = 'PASS'
    except BaseException as error:
        report.update(status='FAIL', error=repr(error))
        raise
    finally:
        report['source_unchanged'] = digest(image) == initial
        report['internal_disk_unchanged'] = digest(internal) == internal_hash
        (work / 'result.json').write_text(json.dumps(report, indent=2) + '\n')
    assert report['source_unchanged'] and report['internal_disk_unchanged']
    print('PASS persistent FAT USB desktop, larger media, Windows-readable logs and internal-root isolation:', work)


if __name__ == '__main__':
    main()
