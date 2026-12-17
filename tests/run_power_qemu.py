# SPDX-License-Identifier: Apache-2.0
"""Exercise logo-menu shutdown in a disposable ext4 image, optionally forcing ACPI fallback."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
sys.path.insert(0, str(ROOT / 'OpenXJ380/tools'))
from run_busyterm_qemu import partition
from run_browser_launch_qemu import StockVM
from run_browser_qemu import read_ppm
import make_disk_image
from run_native_ext4_qemu import ninja_command

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--image', type=Path, default=ROOT / 'XJ380.img')
parser.add_argument('--kernel', type=Path, default=ROOT / 'out/kernel.krl',
                    help='kernel for the normal EFI test; --force-acpi relinks current build objects')
parser.add_argument('--qemu', default=os.environ.get('QEMU_SYSTEM_X86_64', 'qemu-system-x86_64'))
parser.add_argument('--force-acpi', action='store_true', help='wrap power_shutdown only in a temporary test kernel')
parser.add_argument('--smp', type=int, choices=(1, 4), default=4)
parser.add_argument('--battery-percent', type=int, default=None,
                    help='inject the battery SSDT at 0..100 percent, or -1 for an empty battery slot')
args = parser.parse_args()
if args.battery_percent is not None and not -1 <= args.battery_percent <= 100:
    parser.error('--battery-percent must be -1 or 0..100')
kernel = args.kernel.resolve(strict=True)
work = Path(tempfile.mkdtemp(prefix='xj380-power-qemu-'))
print('Power shutdown QEMU workspace:', work, flush=True)
if args.force_acpi:
    probe = work / 'force_acpi.cpp'
    probe.write_text('''#include <efi/boot.h>
extern "C" [[noreturn]] void __real__Z14power_shutdownP16EFI_SYSTEM_TABLEP11BOOT_CONFIG(
    EFI_SYSTEM_TABLE *, BOOT_CONFIG *);
extern "C" [[noreturn]] void __wrap__Z14power_shutdownP16EFI_SYSTEM_TABLEP11BOOT_CONFIG(
    EFI_SYSTEM_TABLE *, BOOT_CONFIG *boot)
{
    EFI_SYSTEM_TABLE unavailable{};
    BOOT_CONFIG native = *boot;
    // Keep the real FADT, but prevent the QEMU fixed-port alternative. CPUID
    // still identifies TCG, so the VirtualBox alternative is also unavailable.
    native.is_qemu = 0;
    __real__Z14power_shutdownP16EFI_SYSTEM_TABLEP11BOOT_CONFIG(&unavailable, &native);
}
''')
    subprocess.run(['clang++', '-std=gnu++17', '-O2', '-ffreestanding', '-nostdlib', '-nostdinc',
                    '-fno-exceptions', '-fno-rtti', '-fno-builtin', '-fno-stack-protector',
                    '-fno-pic', '-fno-pie', '-mcmodel=large', '-mno-red-zone', '-mstackrealign', '-fshort-wchar',
                    '-I', str(ROOT / 'OpenXJ380/include'), '-I', str(ROOT / 'include'),
                    '-c', str(probe), '-o', str(work / 'force_acpi.o')], check=True)
    command = ninja_command('out/kernel.krl')
    kernel = work / 'forced-acpi.krl'
    command[command.index('-o') + 1] = str(kernel)
    command += ['--wrap=_Z14power_shutdownP16EFI_SYSTEM_TABLEP11BOOT_CONFIG', str(work / 'force_acpi.o')]
    subprocess.run(command, check=True, cwd=ROOT)
original = args.image.resolve(strict=True)
before = (original.stat().st_size, original.stat().st_mtime_ns)
image = work / 'system.img'
subprocess.run(['cp', '--reflink=auto', '--sparse=always', '--', str(original), str(image)], check=True)
root_partition = work / 'root.img'
root_offset = partition(image, root_partition)
with image.open('rb') as source:
    source.seek(512)
    header = source.read(512)
    source.seek(struct.unpack_from('<Q', header, 72)[0] * 512)
    table = source.read(128 * 2)
    esp_offset = struct.unpack_from('<Q', table, 128 + 32)[0] * 512
volume = str(image) + '@@' + str(esp_offset)

def debug(command):
    return subprocess.run(['debugfs', '-w', '-R', command, str(root_partition)],
                          capture_output=True, check=True)

def install(source, guest):
    debug('rm ' + guest)
    response = debug('write ' + str(source) + ' ' + guest)
    assert b'Allocated inode:' in response.stdout, response.stderr

install(kernel, '/system/kernel.krl')
install(ROOT / 'out/dock.elf', '/apps/system/dock/dock.elf')
for module in sorted((ROOT / 'out').glob('*.sys')):
    install(module, '/system/mod/' + module.name)
for directory in ['/users/powerprobe', '/users/powerprobe/desktop']:
    if b'Type: directory' not in debug('stat ' + directory).stdout:
        debug('mkdir ' + directory)
install(ROOT / 'out/calc.elf', '/users/powerprobe/desktop/calc.elf')
layout = work / 'desktop_icons.dat'
layout.write_bytes(struct.pack('<III256si', 0x49434f4e, 1, 1, b'calc.elf', 62))
install(layout, '/users/powerprobe/desktop_icons.dat')
for directory in ['/system/licenses', '/system/licenses/third-party', '/system/licenses/third-party/uacpi']:
    if b'Type: directory' not in debug('stat ' + directory).stdout:
        debug('mkdir ' + directory)
for name in ['LICENSE', 'SOURCE.json']:
    install(ROOT / 'OpenXJ380/third_party/uacpi' / name, '/system/licenses/third-party/uacpi/' + name)
for name in ['usereg.dat.pending', 'usereg.dat.commit']:
    debug('rm /system/config/' + name)
def account(name, kind, password):
    return struct.pack('<64si7?5xQQi64s4x', name.encode(), kind, *([True] * 7), 0, 0, 0, password.encode())
accounts = work / 'usereg.dat'
accounts.write_bytes(struct.pack('<i4x', 2) + account('Root', 0, '') +
                     account('powerprobe', 2, 'power123') + bytes(168 * 126))
install(accounts, '/system/config/usereg.dat')
settings = work / 'settings.json'
settings.write_text(json.dumps({'input_method': {'mode': 'en'}}) + '\n')
install(settings, '/settings.json')
with image.open('r+b') as target, root_partition.open('rb') as source:
    target.seek(root_offset)
    shutil.copyfileobj(source, target, 4 * 1024 * 1024)

binding_path = work / 'root.bin'
subprocess.run(['mcopy', '-i', volume, '::/EFI/XJ380/root.bin', str(binding_path)], check=True)
binding = make_disk_image.parse_root_binding(binding_path.read_bytes())
size, checksum = make_disk_image.file_fingerprint(kernel)
binding_path.write_bytes(make_disk_image.root_binding(binding['disk_guid'], binding['root_guid'],
                        binding['esp_guid'], binding['filesystem_uuid'], size, checksum))
for source, destination in [(ROOT / 'out/BOOTX64.efi', '::/EFI/BOOT/BOOTX64.EFI'),
                            (kernel, '::/system/kernel.krl'),
                            (binding_path, '::/EFI/XJ380/root.bin')]:
    subprocess.run(['mcopy', '-o', '-i', volume, str(source), destination], check=True)
print('Temporary image updated with the built EFI loader, kernel, modules and test account.', flush=True)

vm = StockVM(work)
qemu = args.qemu
symbols = {}
for row in subprocess.check_output(['nm', '-S', str(kernel)], text=True).splitlines():
    columns = row.split()
    if len(columns) == 4:
        symbols[columns[3]] = (int(columns[0], 16), int(columns[1], 16))
reset_name = '_ZL13try_efi_resetP16EFI_SYSTEM_TABLE14EFI_RESET_TYPE'
shutdown_name = '_Z14power_shutdownP16EFI_SYSTEM_TABLEP11BOOT_CONFIG'
acpi_name = '_Z13acpi_poweroffP11BOOT_CONFIG'
fallback_name = '_Z17poweroff_fallbackP11BOOT_CONFIG'
qemu_fallback_name = '_Z22qemu_poweroff_fallbackv'
vbox_fallback_name = '_Z24vmware_poweroff_fallbackv'
prepare_name = next(name for name in symbols if 'acpi_runtime_prepare_s5' in name)
filtered = ','.join(f'0x{symbols[name][0]:x}+0x{symbols[name][1]:x}'
                    for name in [reset_name, shutdown_name, acpi_name, fallback_name,
                                 qemu_fallback_name, vbox_fallback_name, prepare_name,
                                 'uacpi_prepare_for_sleep_state'])
instructions = subprocess.run(['objdump', '-d', '--disassemble=' + reset_name, str(kernel)],
                              text=True, capture_output=True, check=True).stdout.splitlines()
for index, line in enumerate(instructions):
    if 'call' in line and '0x68(' in line:
        reset_return_address = int(instructions[index + 1].strip().split(':')[0], 16)
        break
else:
    raise AssertionError('No correct EFI ResetSystem call in the built kernel')
command = [qemu, '-machine', 'q35', '-accel', 'tcg,thread=multi', '-cpu', 'max', '-m', '1024', '-smp', str(args.smp),
           '-bios', str(ROOT / 'OVMF.fd'), '-display', 'none', '-monitor',
           f'unix:{work}/hmp.sock,server=on,wait=off', '-qmp', f'unix:{work}/qmp.sock,server=on,wait=off',
           '-no-reboot', '-serial', 'file:' + str(work / 'serial.log'), '-nic', 'user,model=e1000',
           '-d', 'exec,nochain,guest_errors,cpu_reset', '-dfilter', filtered, '-D', str(work / 'qemu-debug.log'),
           '-drive', f'if=none,id=system,format=raw,file={image},cache=writeback',
           '-device', 'ahci,id=ahci', '-device', 'ide-hd,bus=ahci.0,drive=system,bootindex=0']
if args.battery_percent is not None:
    fixture = bytearray((ROOT / 'tests/fixtures/acpi_battery_ssdt.aml').read_bytes())
    original_charge = b'\x08BCAP\x0a\x37'
    original_presence = b'\x08BPRE\x01'
    assert fixture.count(original_charge) == 1 and fixture.count(original_presence) == 1
    if args.battery_percent < 0:
        fixture = fixture.replace(original_presence, b'\x08BPRE\x00')
    else:
        fixture = fixture.replace(original_charge, b'\x08BCAP\x0a' + bytes([args.battery_percent]))
    fixture[9] = 0
    fixture[9] = (-sum(fixture)) & 255
    battery_table = work / 'battery.aml'
    battery_table.write_bytes(fixture)
    command += ['-acpitable', 'file=' + str(battery_table)]
(work / 'command.json').write_text(json.dumps(command, indent=2) + '\n')
result = {'passed': False, 'workspace': str(work), 'kernel_sha256':
          hashlib.sha256(kernel.read_bytes()).hexdigest(), 'forced_acpi': args.force_acpi, 'smp': args.smp}
if args.battery_percent is not None:
    result['battery_percent'] = args.battery_percent
    result['battery_table_sha256'] = hashlib.sha256(battery_table.read_bytes()).hexdigest()
    result['dock_sha256'] = hashlib.sha256((ROOT / 'out/dock.elf').read_bytes()).hexdigest()
connection = None
with (work / 'qemu.log').open('wb') as output:
    vm.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                  cwd=ROOT, env={**os.environ, 'TMPDIR': str(work)})
    try:
        vm.wait(lambda: 'XJ380 Boot Manager' in vm.serial(), 60, 'boot-menu')
        if 'Root Dir Open Success.' not in vm.serial():
            vm.key('ret')
        vm.wait(lambda: 'Process Name: login' in vm.serial(), 120, 'login')
        last_check = 0.0
        def ready():
            global last_check
            if time.monotonic() - last_check < 2:
                return False
            last_check = time.monotonic()
            width, height, pixels = read_ppm(vm.screenshot('login-ready'))
            return width > 400 and height > 200 and all(
                min(pixels[(182 * width + x) * 3:(182 * width + x) * 3 + 3]) > 220 for x in (155, 380))
        vm.wait(ready, 120, 'password-control')
        vm.click(210, 180)
        time.sleep(1)
        for character in 'power123':
            vm.key(character)
            time.sleep(.5)
        vm.key('ret')
        vm.wait(lambda: 'Process login exit' in vm.serial(), 90, 'password-login')
        vm.wait(lambda: 'Process Name: dock' in vm.serial(), 60, 'desktop')
        vm.wait(lambda: 'ACPI runtime: namespace and EC handlers ready.' in vm.serial() or
                'firmware shutdown remains available.' in vm.serial(), 120, 'acpi-runtime')
        assert 'ACPI runtime: namespace and EC handlers ready.' in vm.serial(), vm.serial()[-4000:]
        last_desktop_check = 0.0
        def desktop_ready():
            global last_desktop_check
            if time.monotonic() - last_desktop_check < 2:
                return False
            last_desktop_check = time.monotonic()
            width, height, pixels = read_ppm(vm.screenshot('desktop-ready'))
            return width > 1182 and height > 600 and all(
                min(pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]) > 180
                for x, y in [(1160, 269), (1182, 278)])
        vm.wait(desktop_ready, 60, 'visible-desktop-icon')
        width, height, _ = read_ppm(vm.screenshot('desktop'))
        if args.battery_percent is not None:
            expected = args.battery_percent
            marker = ('ACPI battery: present=0 count=0 valid=0' if expected < 0 else
                      f'ACPI battery: present=1 count=1 valid=1 percent={expected} ')
            vm.wait(lambda: marker in vm.serial(), 30, 'battery-snapshot')
            time.sleep(2)
            width, height, pixels = read_ppm(vm.screenshot('battery-topbar'))
            battery_x = width * 13 // 16 - 44 + 4 - 10 - 90
            def battery_pixel(x, y):
                return tuple(pixels[(y * width + x) * 3:(y * width + x) * 3 + 3])
            if expected >= 0:
                color = (76, 175, 80) if expected > 20 else (255, 152, 0) if expected > 10 else (244, 67, 54)
                position = (battery_x, 6) if expected == 0 else (battery_x + 1, 8)
                assert battery_pixel(*position) == color, (position, battery_pixel(*position), color)
                assert battery_pixel(battery_x + 22, 10) == ((244, 67, 54) if expected == 0 else (0, 0, 0))
                result['battery_color_rgb'] = color
            else:
                assert not all(battery_pixel(battery_x + x, 6) == (0, 0, 0) for x in range(22))
            result['battery_visible'] = expected >= 0
            result['battery_visual_verified'] = True
        for instance in (1, 2):
            vm.click(1175, 287, double=True)
            vm.wait(lambda: vm.serial().count('Creating User Process. Process Name: calc') >= instance,
                    30, 'ordinary-app-' + str(instance))
            time.sleep(2)
            assert 'Process calc exit' not in vm.serial(), vm.serial()[-4000:]
            vm.screenshot('calc-window-' + str(instance))
        connection = socket.socket(socket.AF_UNIX)
        connection.settimeout(10)
        connection.connect(str(work / 'qmp.sock'))
        reader = connection.makefile('rb')
        greeting = json.loads(reader.readline())
        connection.sendall(b'{"execute":"qmp_capabilities"}\n')
        assert 'return' in json.loads(reader.readline())
        connection.settimeout(60)
        events = []
        def record_events():
            try:
                for line in reader:
                    event = json.loads(line)
                    events.append(event)
                    (work / 'qmp-events.json').write_text(json.dumps(events, indent=2) + '\n')
            except (OSError, ValueError):
                pass
        recorder = threading.Thread(target=record_events, daemon=True)
        recorder.start()
        vm.click(int(width * .1875) + 16, 12)
        time.sleep(1)
        vm.screenshot('logo-menu')
        vm.click(int(width * .1875) + 40, 61)
        time.sleep(1)
        if vm.process.poll() is None:
            vm.screenshot('shutdown-confirm')
            print('Confirming shutdown through the ordinary logo menu.', flush=True)
            vm.key('ret')
        vm.process.wait(timeout=15)
        recorder.join(timeout=3)
        content = vm.serial()
        assert vm.process.returncode == 0
        # Serial records are queued to a task and may not reach COM1 before
        # successful poweroff. Use actual execution, not missing UART text.
        trace = (work / 'qemu-debug.log').read_text()
        assert f'/{symbols[reset_name][0]:016x}/' in trace, trace[-4000:]
        assert f'/{reset_return_address:016x}/' not in trace, 'EFI ResetSystem returned'
        entered_acpi = f'/{symbols[acpi_name][0]:016x}/' in trace
        assert f'/{symbols[prepare_name][0]:016x}/' in trace, 'AML power preparation was not called'
        assert f'/{symbols["uacpi_prepare_for_sleep_state"][0]:016x}/' in trace, 'uACPI S5 preparation was not called'
        assert entered_acpi == args.force_acpi, 'Unexpected final shutdown path'
        # QEMU submits S5 shutdown asynchronously: execution may continue past
        # the register write. The forced probe removes both alternative ports;
        # require guest shutdown with neither VM fallback function executed.
        entered_vm_fallback = any(f'/{symbols[name][0]:016x}/' in trace
                                  for name in [qemu_fallback_name, vbox_fallback_name])
        assert not entered_vm_fallback, 'VM port fallback executed'
        shutdown = [event for event in events if event.get('event') == 'SHUTDOWN']
        assert shutdown and shutdown[-1]['data']['reason'] == 'guest-shutdown', shutdown
        assert not any(event.get('event') == 'RESET' for event in events)
        result.update({'passed': True, 'efi_shutdown_completed': not args.force_acpi, 'acpi_fallback_used': entered_acpi,
                       'vm_port_fallback_used': entered_vm_fallback,
                       'aml_runtime_ready': True, 'aml_s5_preparation_called': True,
                       'ordinary_app_instances': 2,
                       'qmp_shutdown': shutdown[-1], 'efi_execution_trace': str(work / 'qemu-debug.log')})
    except Exception as error:
        result['error'] = repr(error)
        raise
    finally:
        if connection:
            connection.close()
        if vm.process.poll() is None:
            vm.monitor('quit')
            vm.process.wait(timeout=10)
        result['qemu_exit_status'] = vm.process.returncode
        result['source_image_unchanged'] = before == (original.stat().st_size, original.stat().st_mtime_ns)
        (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        print(json.dumps(result, indent=2), flush=True)
assert result['passed'] and result['source_image_unchanged']
