"""Compare the 2D layer with the pre-layer renderer through ordinary desktop input.

Builds a normal XAPI probe and a reference graphics module into an owned directory.
The stock login, desktop and file manager are neither replaced nor wrapped. All
disk mutations target disposable FAT images; shared out/ and XJ380.img stay inputs.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time
import zlib

from gui_window_probe import GuiWindowProbe, _FIELDS
from run_app_text_audit import compile_object, snapshot_link
from run_browser_qemu import read_ppm
from run_busyterm_qemu import TerminalVM
from run_native_ext4_qemu import ROOT, ninja_command
from tools.qemu_acceleration import cpu_arguments


def run(*arguments, **options):
    return subprocess.run([str(value) for value in arguments], cwd=ROOT, check=True, **options)


def digest(path):
    checksum = hashlib.sha256()
    with path.open('rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            checksum.update(block)
    return checksum.hexdigest()


def records(text, prefix):
    decoder = json.JSONDecoder()
    result = []
    for line in text.splitlines(keepends=True):
        if prefix in line:
            payload = line.split(prefix, 1)[1].lstrip()
            try:
                record, end = decoder.raw_decode(payload)
            except json.JSONDecodeError:
                # The serial file is read while the guest can still be writing a
                # record. Ignore only an unfinished tail; a complete malformed
                # line remains a verifier error.
                if line.endswith(('\n', '\r')):
                    raise
                continue
            if payload[end:].strip():
                raise ValueError('Trailing data after ' + prefix.rstrip())
            result.append(record)
    return result


def make_png(path):
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    alpha = (0, 1, 10, 11, 64, 128, 254, 255)
    pixels = b''.join(b'\0' + bytes(channel for x in range(16)
                                  for channel in (40 + x * 9, 50 + y * 11, 180 - x * 5, alpha[x % 8]))
                      for y in range(8))
    path.write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 16, 8, 8, 6, 0, 0, 0)) +
                     chunk(b'IDAT', zlib.compress(pixels)) + chunk(b'IEND', b''))


def build_probe(work, source=None):
    command = ninja_command('out/animation-demo.elf')
    original = next(value for value in command if value.endswith('/animation-demo.elf.o'))
    compile_object(source or ROOT / 'tests/graphics2d_probe.cpp', work / 'probe.o', target=original)
    command = snapshot_link(command, work)
    command = [str(work / 'probe.o') if value.endswith('/' + original) else value for value in command]
    command[command.index('-o') + 1] = str(work / 'probe.elf')
    run(*command)
    return work / 'probe.elf'


def build_reference(work, revision):
    command = ninja_command('out/graphics.sys')
    replacements = {}
    for name in ('graphics/draw.cpp', 'graphics/draw_sheet.cpp', 'graphics/sheet.cpp',
                 'graphics/image/image.cpp', 'font/ttf/ttf.cpp'):
        source = work / 'reference-source' / name
        source.parent.mkdir(parents=True, exist_ok=True)
        source.write_bytes(subprocess.check_output(['git', 'show', revision + ':' + name], cwd=ROOT))
        target = 'out/kmod/graphics/' + str(Path(name).with_suffix('.o'))
        output = work / 'reference-objects' / Path(name).with_suffix('.o')
        output.parent.mkdir(parents=True, exist_ok=True)
        arguments = ninja_command(target)
        arguments[arguments.index('-c') + 1] = str(source)
        arguments[arguments.index('-o') + 1] = str(output)
        arguments[arguments.index('-MF') + 1] = str(output) + '.d'
        run(*arguments, '-iquote', ROOT / Path(name).parent)
        replacements[target] = str(output)
    # Snapshot current unchanged module inputs so later builds cannot alter this reference.
    command = snapshot_link(command, work)
    command = [next((replacement for original, replacement in replacements.items()
                     if value.endswith('/' + original)), value) for value in command]
    command[command.index('-o') + 1] = str(work / 'reference-graphics.sys')
    run(*command)
    return work / 'reference-graphics.sys'


def build_queue_probe(work):
    command = ninja_command('out/e1000.sys')
    original = next(value for value in command if value.endswith('.o'))
    compile_object(ROOT / 'tests/graphics2d_queue_probe.cpp', work / 'queue-probe.o', target=original)
    command = [value for value in command if not value.endswith('.o')]
    command[command.index('-o') + 1] = str(work / 'queue-probe.sys')
    command.append(str(work / 'queue-probe.o'))
    run(*command)
    return work / 'queue-probe.sys'


def dwarf_schema(module):
    """Read the actual ELF's DWARF with the LLVM tool available on build hosts without gdb."""
    tool = shutil.which('llvm-dwarfdump') or shutil.which('llvm-dwarfdump-18')
    assert tool, 'gdb or llvm-dwarfdump is required for read-only GUI geometry observations'
    cache = {}

    def dump(*options):
        return subprocess.check_output([tool, *options, str(module)], text=True)

    def attribute(block, name):
        match = re.search(r'DW_AT_' + name + r'\s+\(([^\n]*)\)', block)
        assert match, (name, block)
        return match[1]

    def blocks(text):
        return re.findall(r'(?ms)^0x([0-9a-f]+):\s+(DW_TAG_\w+)(.*?)(?=^0x[0-9a-f]+:|\Z)', text)

    def type_size(offset):
        if offset in cache:
            return cache[offset]
        entries = blocks(dump('--debug-info=' + offset, '--show-children', '--recurse-depth=1'))
        _, tag, body = entries[0]
        size = re.search(r'DW_AT_byte_size\s+\((0x[0-9a-f]+|[0-9]+)\)', body)
        if size:
            result = int(size[1], 0)
        elif tag == 'DW_TAG_pointer_type':
            result = 8  # GuiWindowProbe accepts x86_64 ELF64 modules only.
        elif tag == 'DW_TAG_array_type':
            result = type_size(attribute(body, 'type').split()[0])
            for _, child_tag, child in entries[1:]:
                if child_tag == 'DW_TAG_subrange_type':
                    count = re.search(r'DW_AT_count\s+\((0x[0-9a-f]+|[0-9]+)\)', child)
                    result *= int(count[1], 0) if count else int(attribute(child, 'upper_bound'), 0) + 1
        else:
            result = type_size(attribute(body, 'type').split()[0])
        cache[offset] = result
        return result

    rows = []
    for name, members in _FIELDS.items():
        roots = blocks(dump('--name=' + name))
        entry = next((entry for entry in roots if entry[1] == 'DW_TAG_structure_type' and
                      'DW_AT_byte_size' in entry[2]), None)
        if entry is None:
            alias = next(entry for entry in roots if entry[1] == 'DW_TAG_typedef')
            target = attribute(alias[2], 'type').split()[0]
            entry = blocks(dump('--debug-info=' + target, '--recurse-depth=0'))[0]
        offset, _, root = entry
        rows.append(f'GUI_SCHEMA {name}.size {int(attribute(root, "byte_size"), 0)}')
        children = blocks(dump('--debug-info=0x' + offset, '--show-children', '--recurse-depth=1'))
        for member in members:
            body = next(body for _, tag, body in children if tag == 'DW_TAG_member' and
                        attribute(body, 'name') == '"' + member + '"')
            rows.append(f'GUI_SCHEMA {name}.{member}.offset {int(attribute(body, "data_member_location"), 0)}')
            rows.append(f'GUI_SCHEMA {name}.{member}.size {type_size(attribute(body, "type").split()[0])}')
    return '\n'.join(rows)


class RenderVM(TerminalVM):
    def __init__(self, folder, image, module, *, native_gl=False, native_2d=False, memory_mib=1024,
                 gpu_interface='vga', accel='tcg', gl_profile='on', runtime_dir=None):
        cpu = cpu_arguments(accel)
        if gl_profile not in ('on', 'core', 'es'):
            raise ValueError('Unsupported native GL profile')
        folder.mkdir()
        super().__init__(folder, runtime_dir)
        self.module = module
        self.observer = None
        self.schema = dwarf_schema(module) if not shutil.which('gdb') else None
        self.menu_entered = False
        command = ['qemu-system-x86_64', '-machine', 'q35', *cpu,
                   *(['-accel', 'tcg'] if accel == 'tcg' else []),
                   '-m', str(memory_mib), '-smp', '4', '-bios', str(ROOT / 'OVMF.fd'), '-display', 'none',
                   '-monitor', f'unix:{self.runtime}/hmp.sock,server=on,wait=off', '-no-reboot',
                   '-serial', 'file:' + str(self.runtime / 'serial.log'), '-nic', 'none',
                   '-drive', f'if=none,id=system,format=raw,file={image},cache=writeback',
                   '-device', 'ahci,id=ahci', '-device', 'ide-hd,bus=ahci.0,drive=system,bootindex=0']
        if native_gl:
            command[command.index('-display') + 1] = 'sdl,gl=' + gl_profile
            command.extend(['-vga', 'none', '-device',
                            'virtio-vga-gl' if gpu_interface == 'vga' else 'virtio-gpu-gl-pci'])
        elif native_2d:
            command.extend(['-vga', 'none', '-device',
                            'virtio-vga' if gpu_interface == 'vga' else 'virtio-gpu-pci'])
        (folder / 'command.json').write_text(json.dumps(command, indent=2) + '\n')
        self.output = (folder / 'qemu.log').open('wb')
        self.process = subprocess.Popen(command, cwd=ROOT, stdout=self.output, stderr=subprocess.STDOUT,
                                        stdin=subprocess.DEVNULL,
                                        env={**os.environ, 'TMPDIR': str(folder),
                                             **({'SDL_VIDEODRIVER': 'x11'} if native_gl else {})})

    def healthy(self):
        text = super().healthy()
        if 'XJ380 Boot Manager' in text and not self.menu_entered:
            self.menu_entered = True
            self.monitor('sendkey ret 40')
        for row in records(text, 'G2D_QEMU_FRAME '):
            assert row['mismatches'] == 0, row
        assert 'startup timed out' not in text, text[-4000:]
        for marker in ('Kernel heap extend failed', 'Sheet snapshot allocation failed', 'Failed to allocate memory!!!',
                       'Video Initialize Failed', 'UNSUPPORTED_PIXEL_FORMAT', 'ROOT: STOP - bound root rejected'):
            assert marker not in text, 'Desktop startup/rendering failure: ' + marker + '\n' + text[-4000:]
        return text

    def window_state(self, *, include_fullscreen=False):
        if self.observer is None:
            self.observer = GuiWindowProbe(module=self.module, serial=self.serial(), _schema_output=self.schema)
        return self.observer.snapshot(self, include_fullscreen=include_fullscreen)

    def move_to(self, x, y):
        if self.observer is None:
            self.window_state()
        for _ in range(150):
            current = self.observer.read_pointer(self)
            assert current['available'], current
            dx, dy = x - current['x'], y - current['y']
            if abs(dx) <= 1 and abs(dy) <= 1:
                return
            self.monitor(f'mouse_move {max(-32, min(32, dx))} {max(-32, min(32, dy))}')
            time.sleep(.09)
        raise AssertionError('mouse failed to reach target')

    def click(self, x, y, double=False, **_):
        self.monitor('mouse_button 0')
        self.move_to(x, y)
        for _ in range(2 if double else 1):
            self.monitor('mouse_button 1')
            time.sleep(.12)
            self.monitor('mouse_button 0')
            time.sleep(.15)

    def drag(self, start, end):
        self.move_to(*start)
        self.monitor('mouse_button 1')
        time.sleep(.2)
        self.move_to(*end)
        self.monitor('mouse_button 0')
        time.sleep(.5)

    def probe_window(self):
        deadline = time.monotonic() + 5
        while True:
            result = self.window_state()
            if result['available']:
                return next(window for window in result['windows'] if 'G2D Render Regression' in window['title'])
            if not any('window lifetime gate is busy' in item for item in result.get('diagnostics', [])):
                assert result['available'], result
            if time.monotonic() >= deadline:
                assert result['available'], result
            time.sleep(.05)

    def login(self, signup=False):
        self.wait(lambda: 'Creating User Process. Process Name: login' in self.serial(), 180, 'login')
        time.sleep(3)
        self.screenshot('login')
        if signup:
            self.text('g2duser')
            self.key('tab')
            self.text('framepass123')
            self.key('tab')
        self.text('framepass123')
        self.key('ret')
        self.wait(lambda: 'graphics: desktop launch pid=' in self.serial() and
                  'graphics: dock launch attempt=' in self.serial(), 180, 'desktop')
        time.sleep(4)
        self.screenshot('desktop')

    def close(self):
        if self.process.poll() is None:
            self.monitor('quit')
            self.process.wait(timeout=15)
        self.output.close()
        if self.runtime != self.work and (self.runtime / 'serial.log').is_file():
            shutil.copyfile(self.runtime / 'serial.log', self.work / 'serial.log')
        (self.work / 'input.json').write_text(json.dumps(self.timeline, indent=2) + '\n')
        assert self.process.returncode == 0, ('QEMU exit', self.process.returncode, str(self.work / 'qemu.log'))


def copy_image(source, destination):
    run('cp', '--reflink=auto', '--sparse=always', source, destination)


def crop_probe(vm, label):
    window = vm.probe_window()
    width, height, pixels = read_ppm(vm.screenshot(label))
    geometry = window['geometry']
    left, top = geometry['bx'] + 12, geometry['by'] + 27
    region = b''.join(pixels[((top + row) * width + left) * 3:((top + row) * width + left + 320) * 3]
                      for row in range(180))
    assert len(region) == 320 * 180 * 3
    (vm.work / (label + '.rgb')).write_bytes(region)
    return {'window': window, 'sha256': hashlib.sha256(region).hexdigest(), 'bytes': len(region)}


def exercise(vm, full, after_probe=None):
    vm.login()
    vm.click(1160, 275, double=True)
    vm.wait(lambda: records(vm.serial(), 'G2D_QEMU_FRAME '), 100, 'probe-frame')
    time.sleep(2)
    report = {'initial': crop_probe(vm, 'probe-initial')}
    geometry = vm.probe_window()['geometry']
    vm.drag((geometry['bx'] + 120, geometry['by'] + 12),
            (geometry['bx'] + 210, geometry['by'] + 72))
    moved = vm.probe_window()['geometry']
    assert (moved['bx'], moved['by']) != (geometry['bx'], geometry['by']), (geometry, moved)
    report['moved'] = crop_probe(vm, 'probe-moved')
    previous = len(records(vm.serial(), 'G2D_QEMU_FRAME '))
    vm.drag((moved['bx'] + moved['width'] - 4, moved['by'] + moved['height'] - 4),
            (moved['bx'] + moved['width'] + 66, moved['by'] + moved['height'] + 36))
    vm.wait(lambda: len(records(vm.serial(), 'G2D_QEMU_FRAME ')) > previous, 60, 'resize-frame')
    resized = vm.probe_window()
    assert resized['content_width'] > report['initial']['window']['content_width'], resized
    time.sleep(1)
    report['resized'] = crop_probe(vm, 'probe-resized')
    geometry = resized['geometry']
    vm.click(geometry['bx'] + 300, geometry['by'] + 180)
    vm.key('c')
    vm.wait(lambda: records(vm.serial(), 'G2D_QEMU_CAPTURE '), 60, 'native-capture')
    capture = records(vm.serial(), 'G2D_QEMU_CAPTURE ')[-1]
    assert capture['status'] == 0 and capture['width'] == 1280 and capture['height'] == 768, capture
    report['capture'] = capture
    if after_probe:
        report['resident_paint'] = after_probe(vm)
    if full:
        def file_manager_windows():
            return [row for row in vm.window_state().get('windows', []) if row.get('app') == 'fmanager']

        for index in range(15):
            previous = vm.serial().count('Creating User Process. Process Name: fmanager')
            vm.click(286, 12)
            vm.wait(lambda: vm.serial().count('Creating User Process. Process Name: fmanager') > previous,
                    60, 'fmanager-' + str(index))
            time.sleep(.5)
            for _ in range(3):
                if not vm.approve_permission():
                    break
        # Keep the existing launch cadence. Verify the complete resulting stack
        # instead of inserting a per-window throttle that can hide pressure.
        def record_complete_stack():
            windows = file_manager_windows()
            if len(windows) < 15:
                return False
            # Retain the accepted, gate-validated snapshot. A second immediate
            # read can legitimately report unavailable while the live GUI gate
            # is busy; that must not erase the stack just observed by this wait.
            report['file_manager_windows'] = windows
            return True

        vm.wait(record_complete_stack, 60, 'fifteen-file-manager-windows')
        assert len(report['file_manager_windows']) >= 15
        vm.screenshot('fifteen-file-managers')
        previous_fullscreen = {row['window'] for row in vm.window_state(include_fullscreen=True).get('windows', [])
                               if row['type'] == 2}
        vm.click(321, 12)
        vm.wait(lambda: 'Creating User Process. Process Name: ctrlmenu' in vm.serial(), 60, 'control-center')
        def control_center_windows():
            # This ABI's create_window_fscr does not copy the supplied title.
            # Observe the newly created fullscreen node rather than treating a
            # process-start string or an absent title as a completed window.
            return [row for row in vm.window_state(include_fullscreen=True).get('windows', [])
                    if row['type'] == 2 and row['window'] not in previous_fullscreen]

        def record_control_center_window():
            windows = control_center_windows()
            if not windows:
                return False
            # Retain this accepted snapshot. Another immediate observation can
            # legitimately find the lifetime gate busy while the panel draws.
            report['control_center_window'] = windows[0]
            return True

        vm.wait(record_control_center_window, 60, 'control-center-window')
        assert report['control_center_window']['geometry'] == {'bx': 0, 'by': 0, 'width': 1280, 'height': 768}
        time.sleep(3)
        vm.screenshot('control-center')
        vm.click(600, 88)
        time.sleep(1)
        vm.click(110, 235)
        time.sleep(1)
        vm.screenshot('appearance')
        report['file_managers'] = 15
        report['full_desktop_acceptance'] = True
    report['frames'] = records(vm.healthy(), 'G2D_QEMU_FRAME ')
    assert all(row['mismatches'] == 0 for row in report['frames'])
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--reference', default='1c9c88d071d245dffaa2300fd34ee770aa667c1f',
                        help='reference revision; default is the commit immediately before the 2D layer')
    parser.add_argument('--resume', action='store_true', help='reuse this runner\'s completed signup fixture')
    parser.add_argument('--queue-probe', action='store_true', help='stage an optional module to check the real 2D worker')
    args = parser.parse_args()
    work = args.artifact_dir.resolve()
    work.mkdir(mode=0o700, exist_ok=args.resume)
    original = digest(args.image)
    probe = build_probe(work)
    reference = work / 'reference-graphics.sys' if args.resume else build_reference(work, args.reference)
    candidate = work / 'candidate-graphics.sys'
    if not args.resume:
        shutil.copy2(ROOT / 'out/graphics.sys', candidate)
        shutil.copy2(ROOT / 'out/gpu.sys', work / 'gpu.sys')
        shutil.copy2(ROOT / 'out/kernel.krl', work / 'kernel.krl')
        shutil.copy2(ROOT / 'out/BOOTX64.efi', work / 'BOOTX64.efi')
        make_png(work / 'alpha.png')
    template = work / 'authenticated.img'
    if not args.resume:
        copy_image(args.image, template)
    else:
        assert (work / 'signup/desktop.png').is_file() and template.is_file() and probe.is_file()
    volume = str(template) + '@@1048576'
    if not args.resume:
        run('mcopy', '-o', '-i', volume, work / 'kernel.krl', '::/system/kernel.krl')
        run('mcopy', '-o', '-i', volume, work / 'BOOTX64.efi', '::/EFI/BOOT/BOOTX64.EFI')
        run('mcopy', '-o', '-i', volume, work / 'gpu.sys', '::/system/mod/gpu.sys')
        for suffix in ('', '.pending', '.commit'):
            subprocess.run(['mdel', '-i', volume, '::/system/config/usereg.dat' + suffix],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        run('mcopy', '-o', '-i', volume, candidate, '::/system/mod/graphics.sys')
        signup = RenderVM(work / 'signup', template, candidate)
        try:
            signup.login(signup=True)
        finally:
            signup.close()
    home = '::/users/g2duser'
    run('mcopy', '-o', '-i', volume, probe, home + '/desktop/g2d-probe.elf')
    (work / 'icons.dat').write_bytes(struct.pack('<III256si', 0x49434f4e, 1, 1, b'g2d-probe.elf', 62))
    run('mcopy', '-o', '-i', volume, work / 'icons.dat', home + '/desktop_icons.dat')
    run('mcopy', '-o', '-i', volume, work / 'alpha.png', '::/system/resources/g2d-alpha.png')
    queue_module = build_queue_probe(work) if args.queue_probe else None
    results = {'signup': True, 'kernel_probe': False, 'ready_override': False, 'cpus': 4, 'accel': 'tcg',
               'kernel_sha256': digest(work / 'kernel.krl') if (work / 'kernel.krl').exists() else None,
               'gpu_sha256': digest(work / 'gpu.sys') if (work / 'gpu.sys').exists() else None,
               'candidate_sha256': digest(candidate),
               'reference_sha256': digest(reference),
               'reference_revision': subprocess.check_output(
                   ['git', 'rev-parse', args.reference], cwd=ROOT, text=True).strip(),
               'reference_sources_sha256': {str(path.relative_to(work / 'reference-source')): digest(path)
                                            for path in sorted((work / 'reference-source').rglob('*.cpp'))},
               'reference_uses_2d_api': any(b'g2d_' in path.read_bytes()
                                            for path in (work / 'reference-source').rglob('*.cpp'))}
    for name, module in (('reference', reference), ('candidate', candidate)):
        suffix = 0
        folder = work / name
        while folder.exists():
            suffix += 1
            folder = work / (name + '-' + str(suffix))
        image = folder.with_suffix('.img')
        copy_image(template, image)
        run('mcopy', '-o', '-i', str(image) + '@@1048576', module, '::/system/mod/graphics.sys')
        if queue_module and name == 'candidate':
            run('mcopy', '-o', '-i', str(image) + '@@1048576', queue_module, '::/system/mod/g2d-test.sys')
        vm = RenderVM(folder, image, module)
        try:
            results[name] = exercise(vm, name == 'candidate')
            if queue_module and name == 'candidate':
                serial = vm.serial()
                assert 'G2D_QUEUE_PASS' in serial and 'G2D_QUEUE_FAIL' not in serial, serial[-12000:]
                results[name]['queue_checks'] = records(serial, 'G2D_QUEUE_CHECK ')
        except Exception:
            vm.screenshot('failure')
            raise
        finally:
            vm.close()
    for label in ('initial', 'moved', 'resized'):
        assert results['reference'][label]['sha256'] == results['candidate'][label]['sha256'], label
    results['source_image_unchanged'] = digest(args.image) == original
    assert results['source_image_unchanged']
    results['status'] = 'PASS'
    (work / 'result.json').write_text(json.dumps(results, indent=2, ensure_ascii=False) + '\n')
    print('PASS signup/login, exact reference-renderer crops, native pixel/capture checks, drag/resize and 15 launches:', work)


if __name__ == '__main__':
    main()
