"""Compare private XAPI paint transactions on CPU and the real VirGL backend.

The input is a GPT image with an ext4 root and a FAT ESP. Only disposable
clones receive matched binaries, test credentials and the ordinary XAPI probe.
Kernel/root binding checks stay enabled. Native GL output is captured from
QEMU's realized window; software host GL establishes correctness, not speed.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import tempfile
import time
import uuid

from host_gl_identity import identity
from run_busyterm_qemu import partition
from run_graphics2d_qemu import build_probe, copy_image, digest, exercise, make_png, records
from run_graphics_desktop_gpu_qemu import DesktopVM
from run_native_ext4_qemu import ROOT
from run_browser_qemu import read_ppm
from tools.build_guard import require_unlocked


def command(*args):
    return subprocess.run([str(arg) for arg in args], check=True, capture_output=True)


def image_tools():
    spec = importlib.util.spec_from_file_location('paint_image_tools', ROOT / 'OpenXJ380/tools/make_disk_image.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def prepare(image, binaries, probe, work, mode, new_machine=False):
    """Preserve the source disk's identities while updating its private clone."""
    root = work / (mode + '-root.img')
    root_offset = partition(image, root)
    # A stopped input can contain a committed journal awaiting replay. Host
    # debugfs edits must follow that replay, or boot replay can overwrite the
    # newly injected files with older directory/inode records.
    recovery = subprocess.run(['e2fsck', '-fy', str(root)], capture_output=True)
    (work / (mode + '-journal-recovery.log')).write_bytes(recovery.stdout + recovery.stderr)
    assert recovery.returncode in (0, 1), 'fixture journal recovery failed'

    def debug(request, writable=False):
        result = command('debugfs', *(['-w'] if writable else []), '-R', request, root)
        if writable:
            with (work / (mode + '-debugfs.log')).open('ab') as output:
                output.write(request.encode() + b'\n' + result.stdout + result.stderr)
        return result.stdout

    def directory(path):
        if path == '/' or b'Type: directory' in debug('stat ' + path):
            return
        directory(str(Path(path).parent))
        debug('mkdir ' + path, True)
        assert b'Type: directory' in debug('stat ' + path), path

    def write(path, source):
        directory(str(Path(path).parent))
        debug('rm ' + path, True)
        result = debug(f'write {source} {path}', True)
        assert b'Allocated inode:' in result, path
        debug(f'set_inode_field {path} mode 0100755', True)
        assert debug('cat ' + path) == source.read_bytes(), 'readback differs: ' + path

    def files(path):
        for row in debug('ls -p ' + path).decode().splitlines():
            fields = row.split('/')
            if len(fields) < 7 or fields[5] in ('.', '..'):
                continue
            child = path.rstrip('/') + '/' + fields[5]
            if stat.S_ISDIR(int(fields[2], 8)):
                yield from files(child)
            else:
                yield child

    updated = {}
    # Update existing product modules/apps/libraries by their installed names.
    # Linux packages in the fixture stay intact; no runtime download is needed.
    for base in ('/system/mod', '/system/lib', '/apps'):
        for path in files(base):
            source = binaries / Path(path).name
            if source.is_file():
                write(path, source)
                updated[path] = digest(source)
    for name in ('login', 'desktop', 'dock', 'fmanager', 'ctrlmenu'):
        assert f'/apps/system/{name}/{name}.elf' in updated, 'missing product app: ' + name
    assert '/system/mod/graphics.sys' in updated
    if (binaries / 'gpu.sys').is_file() and '/system/mod/gpu.sys' not in updated:
        write('/system/mod/gpu.sys', binaries / 'gpu.sys')
        updated['/system/mod/gpu.sys'] = digest(binaries / 'gpu.sys')
    write('/system/kernel.krl', binaries / 'kernel.krl')
    for name in ('gpu-probe.sys', 'g2d-test.sys'):
        debug('rm /system/mod/' + name, True)
    # The CPU boot creates an account through the stock OOBE. The GPU boot
    # keeps that committed journal and exercises an ordinary cold login.
    if new_machine:
        for suffix in ('', '.pending', '.commit'):
            debug('rm /system/config/usereg.dat' + suffix, True)
    for name in ('settings.json.ime-new', 'settings.json.ime-backup'):
        debug('rm /' + name, True)
    directory('/users/g2duser/desktop')
    write('/users/g2duser/desktop/g2d-probe.elf', probe)
    icons = work / 'icons.dat'
    icons.write_bytes(struct.pack('<III256si', 0x49434f4e, 1, 1, b'g2d-probe.elf', 62))
    write('/users/g2duser/desktop_icons.dat', icons)
    write('/system/resources/g2d-alpha.png', work / 'alpha.png')
    config = work / 'backend.conf'
    config.write_text(mode + '\n')
    write('/config/graphics/backend.conf', config)
    settings = json.loads(debug('cat /settings.json') or '{}')
    settings.setdefault('input_method', {})['mode'] = 'en'
    preferences = work / 'settings.json'
    preferences.write_text(json.dumps(settings) + '\n')
    write('/settings.json', preferences)
    checked = subprocess.run(['e2fsck', '-fn', str(root)], capture_output=True)
    (work / (mode + '-filesystem-check.log')).write_bytes(checked.stdout + checked.stderr)
    assert checked.returncode == 0, 'inconsistent injected fixture'
    with image.open('r+b') as target, root.open('rb') as source:
        target.seek(root_offset)
        shutil.copyfileobj(source, target)

    # ESP is partition 2 in these bound ext4 images. Read the actual table,
    # validate all identities and regenerate both kernel fingerprints.
    with image.open('rb') as source:
        source.seek(512)
        header = source.read(512)
        table_lba, = struct.unpack_from('<Q', header, 72)
        entry_size, = struct.unpack_from('<I', header, 84)
        source.seek(table_lba * 512)
        first, second = source.read(entry_size), source.read(entry_size)
    assert second[:16] == uuid.UUID('c12a7328-f81f-11d2-ba4b-00a0c93ec93b').bytes_le
    esp_offset = struct.unpack_from('<Q', second, 32)[0] * 512
    volume = str(image) + '@@' + str(esp_offset)
    tools = image_tools()
    old = command('mtype', '-i', volume, '::/EFI/XJ380/root.bin').stdout
    binding = tools.parse_root_binding(old)
    assert binding['filesystem'] == 'ext4'
    assert binding['disk_guid'].bytes_le == header[56:72]
    assert binding['root_guid'].bytes_le == first[16:32]
    assert binding['esp_guid'].bytes_le == second[16:32]
    size, checksum = tools.file_fingerprint(binaries / 'kernel.krl')
    payload = tools.root_binding(binding['disk_guid'], binding['root_guid'], binding['esp_guid'],
                                 binding['filesystem_uuid'], size, checksum)
    new_binding = work / (mode + '-root.bin')
    new_binding.write_bytes(payload)
    for source, guest in ((binaries / 'BOOTX64.efi', '::/EFI/BOOT/BOOTX64.EFI'),
                          (binaries / 'kernel.krl', '::/system/kernel.krl'),
                          (new_binding, '::/EFI/XJ380/root.bin')):
        command('mcopy', '-o', '-i', volume, source, guest)
        assert command('mtype', '-i', volume, guest).stdout == source.read_bytes(), guest
    root.unlink()
    return {'updated_files': updated, 'root_offset': root_offset, 'esp_offset': esp_offset,
            'root_binding_sha256': digest(new_binding), 'kernel_size': size, 'kernel_crc32c': checksum,
            'journal_recovery_status': recovery.returncode, 'filesystem_check_status': checked.returncode}


class FirstAccountVM(DesktopVM):
    def login(self, signup=False):
        super().login(signup=True)


def serial_overlay_visible(width, height, pixels):
    # The development panel has a cyan border eight pixels in from the
    # right and bottom edges. Sample both horizontal borders in real scanout.
    left = width - 404
    border = bytes((102, 187, 212)) * 16
    return all(pixels[(y * width + left) * 3:(y * width + left + 16) * 3] == border
               for y in (height - 180, height - 9))


def exercise_resident(vm, require_overlay=False):
    report = {}
    for sequence, (sample_x, sample_y, color) in enumerate(
            ((140, 2, bytes((34, 51, 68))), (180, 50, bytes((190, 70, 30))),
             (20, 100, bytes((31, 61, 91))),
             (196, 120, bytes((70, 120, 170))),
             (250, 160, bytes((17, 210, 85)))), 1):
        vm.key('r')
        vm.wait(lambda: len(records(vm.serial(), 'G2D_PAINT_RESIDENT ')) >= sequence,
                60, 'resident-commit-' + str(sequence))
        commit = records(vm.serial(), 'G2D_PAINT_RESIDENT ')[-1]
        assert commit['sequence'] == sequence and commit['status'] == 0, commit

        def visible():
            # EndPaint publishes damage before asynchronous scanout completes.
            # Observe the independent opaque sentinel before saving the entire
            # crop, which also includes transparent and unchanged seed pixels.
            window = vm.probe_window()
            width, height, pixels = read_ppm(vm.screenshot('resident-' + str(sequence)))
            if require_overlay and not serial_overlay_visible(width, height, pixels):
                return False
            geometry = window['geometry']
            left, top = geometry['bx'] + 12, geometry['by'] + 27
            crop = b''.join(pixels[((top + row) * width + left) * 3:
                                  ((top + row) * width + left + 320) * 3] for row in range(180))
            assert len(crop) == 320 * 180 * 3
            if any(crop[((sample_y + y) * 320 + sample_x) * 3:
                        ((sample_y + y) * 320 + sample_x + 8) * 3] != color * 8 for y in range(8)):
                return False
            (vm.work / ('resident-' + str(sequence) + '.rgb')).write_bytes(crop)
            report[str(sequence)] = {'sha256': hashlib.sha256(crop).hexdigest(), 'bytes': len(crop), 'commit': commit}
            if require_overlay:
                report[str(sequence)]['serial_overlay_visible'] = True
            return True

        vm.wait(visible, 60, 'resident-visible-' + str(sequence))
    vm.key('v')
    vm.wait(lambda: records(vm.serial(), 'G2D_PAINT_RESIDENT_VERIFY '), 60, 'resident-cpu-readback')
    verified = records(vm.serial(), 'G2D_PAINT_RESIDENT_VERIFY ')[-1]
    assert verified['sequence'] == 5 and verified['mismatches'] == 0 and verified['checked_pixels'] == 57408, verified
    report['readback'] = verified
    previous = len(records(vm.serial(), 'G2D_QEMU_FRAME '))
    vm.key('p')
    vm.wait(lambda: len(records(vm.serial(), 'G2D_QEMU_FRAME ')) > previous, 60, 'checkpoint-frame-restored')
    time.sleep(.5)
    return report


def exercise_partial_scanout(vm, keep_visible=False):
    def overlay_visible(label):
        return serial_overlay_visible(*read_ppm(vm.screenshot(label)))

    if keep_visible:
        vm.wait(lambda: overlay_visible('scanout-overlay-before'), 15, 'serial-overlay-visible')
        result = exercise_resident(vm, require_overlay=True)
        vm.wait(lambda: overlay_visible('scanout-overlay-after'), 15, 'serial-overlay-still-visible')
        result['serial_overlay_toggled'] = False
        return result

    deadline = time.monotonic() + 3
    overlay = overlay_visible('scanout-overlay-before')
    while not overlay and time.monotonic() < deadline:
        # A clean frame can briefly be visible before overlay composition.
        time.sleep(.1)
        overlay = overlay_visible('scanout-overlay-before')
    if overlay:
        # Exercise the clean resident scene independently of the output used
        # with the overlay enabled, then restore the user's prior visibility.
        vm.key('ctrl-alt-l')
        vm.wait(lambda: not overlay_visible('scanout-overlay-hidden'), 15, 'serial-overlay-hidden')
    result = exercise_resident(vm)
    if overlay:
        vm.key('ctrl-alt-l')
        vm.wait(lambda: overlay_visible('scanout-overlay-restored'), 15, 'serial-overlay-restored')
    result['serial_overlay_toggled'] = overlay
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, default=ROOT / 'XJ380.img')
    parser.add_argument('--binaries', type=Path, default=ROOT / 'out')
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--full', action='store_true', help='also exercise fifteen apps and the control center')
    scanout = parser.add_mutually_exclusive_group()
    scanout.add_argument('--require-partial-scanout', action='store_true',
                         help='require an acknowledged VirGL damage copy with the serial overlay hidden')
    scanout.add_argument('--require-overlay-scanout', action='store_true',
                         help='verify an acknowledged VirGL damage copy with the serial overlay still visible')
    parser.add_argument('--keep-images', action='store_true')
    args = parser.parse_args()
    require_unlocked(ROOT)
    work = args.artifact_dir.resolve()
    work.mkdir(mode=0o700)
    original = digest(args.image)
    result = {'status': 'RUNNING', 'source_image_sha256': original,
              'full_desktop': args.full, 'host_gl': identity(), 'cases': {}}
    binaries = work / 'binaries'
    binaries.mkdir()
    for path in args.binaries.iterdir():
        if path.is_file() and (path.suffix in ('.elf', '.sys') or path.name in ('kernel.krl', 'BOOTX64.efi') or
                               '.so' in path.name):
            shutil.copy2(path, binaries / path.name)
    result['binaries'] = {path.name: digest(path) for path in binaries.iterdir()}
    try:
        probe = build_probe(work, source=ROOT / 'tests/paint_gpu_resident_probe.cpp')
        result['probe_sha256'] = digest(probe)
        make_png(work / 'alpha.png')
        for mode in ('cpu', 'auto'):
            image = work / (mode + '.img')
            copy_image(args.image if mode == 'cpu' else work / 'cpu.img', image)
            seeded = prepare(image, binaries, probe, work, mode, new_machine=mode == 'cpu')
            # Keep the Unix socket and concurrently read serial log on Linux.
            # Write large captures directly to the artifact directory.
            with tempfile.TemporaryDirectory(prefix='xj380-paint-gpu-', dir='/tmp') as directory:
                folder = work / mode
                vm_type = FirstAccountVM if mode == 'cpu' else DesktopVM
                vm = vm_type(folder, image, binaries / 'graphics.sys', runtime_dir=Path(directory))
                try:
                    if args.require_overlay_scanout:
                        def exercise_paint(display):
                            return exercise_partial_scanout(display, keep_visible=True)
                    else:
                        exercise_paint = exercise_partial_scanout if args.require_partial_scanout else exercise_resident
                    report = exercise(vm, args.full, after_probe=exercise_paint)
                    serial = vm.healthy()
                    frames = records(serial, 'G2D_QEMU_FRAME ')
                    assert len(frames) >= 2 and all(row['mismatches'] == 0 for row in frames), frames
                    batches = [dict(zip(('commands', 'fills', 'blits', 'composites', 'device_commands', 'cpu_commands'),
                                        map(int, row))) for row in
                               re.findall(r'gpu paint: batch commands=(\d+) fills=(\d+) blits=(\d+) composites=(\d+) '
                                          r'device_commands=(\d+) cpu_commands=(\d+)',
                                          serial)]
                    resident = [dict(zip(('commands', 'seed', 'fills', 'blits', 'composites',
                                          'device_commands', 'cpu_commands', 'patch'), map(int, row)))
                                for row in re.findall(r'gpu paint: resident commands=(\d+) seed=(\d+) fills=(\d+) '
                                                      r'blits=(\d+) composites=(\d+) device_commands=(\d+) '
                                                      r'cpu_commands=(\d+) patch=(\d+)', serial)]
                    partial = [dict(zip(('x', 'y', 'width', 'height', 'display_width', 'display_height'),
                                        map(int, row)))
                               for row in re.findall(r'gpu virgl: partial scanout copy x=(\d+) y=(\d+) '
                                                     r'width=(\d+) height=(\d+) display=(\d+)x(\d+)', serial)]
                    overlay_copies = [dict(zip(('pixels', 'display_width', 'display_height'), map(int, row)))
                                      for row in re.findall(r'gpu virgl: retained overlay partial scanout '
                                                           r'pixels=(\d+) display=(\d+)x(\d+)', serial)]
                    if mode == 'auto':
                        assert 'gpu desktop: native frame visible width=1280 height=768' in serial
                        assert 'CPU display recovery' not in serial
                        if args.require_partial_scanout or args.require_overlay_scanout:
                            assert partial, 'The realized VirGL output never used partial scanout'
                        if args.require_overlay_scanout:
                            assert overlay_copies, 'No decorated scene acknowledged partial scanout'
                        assert all(0 < row['pixels'] < row['display_width'] * row['display_height']
                                   for row in overlay_copies), overlay_copies
                        for row in partial:
                            assert 0 < row['width'] and row['x'] + row['width'] <= row['display_width'], row
                            assert 0 < row['height'] and row['y'] + row['height'] <= row['display_height'], row
                            assert (row['width'] * row['height'] <
                                    row['display_width'] * row['display_height']), row
                        assert batches and all(row['device_commands'] > 0 and row['cpu_commands'] == 0
                                               for row in batches), batches
                        assert any(row['fills'] >= 2 and row['blits'] >= 2 and row['composites'] >= 1 and
                                   row['device_commands'] == row['commands'] for row in batches), batches
                        assert {row['seed'] for row in resident} == {0, 1}, resident
                        # All three probe frames must remain resident. A later
                        # unseeded fill must not disguise a checkpointed first
                        # frame, or a missing seed copy in the warm sequence.
                        assert any(not row['patch'] and row['seed'] == 0 and row['fills'] == 9 and
                                   row['blits'] == row['composites'] == 0 for row in resident), resident
                        assert any(not row['patch'] and row['seed'] == 1 and row['fills'] == 1 and
                                   row['blits'] == row['composites'] == 0 for row in resident), resident
                        assert all(row['device_commands'] == row['commands'] and not row['cpu_commands']
                                   for row in resident), resident
                        assert all(row['commands'] == row['seed'] + row['fills'] + row['blits'] + row['composites']
                                   for row in resident), resident
                        assert any(not row['patch'] and row['seed'] == 1 and row['fills'] >= 1 and row['blits'] >= 2 and
                                   row['composites'] >= 1 for row in resident), resident
                        assert any(row['patch'] and row['seed'] == 1 and row['fills'] == 7 and
                                   row['blits'] == 2 and row['composites'] == 1 for row in resident), resident
                        assert any(row['patch'] and row['seed'] == 1 and row['fills'] == 1 and
                                   row['blits'] == row['composites'] == 0 for row in resident), resident
                        assert 'gpu paint: resident rejected ' not in serial
                    else:
                        assert 'gpu desktop: initialize' not in serial and not batches and not resident
                        assert not partial and not overlay_copies
                    report.update({'frames': frames, 'paint_batches': batches, 'resident_batches': resident, 'fixture': seeded,
                                   'authentication': 'first-account' if mode == 'cpu' else 'cold-login',
                                   'partial_scanout': partial, 'retained_overlay_scanout': overlay_copies})
                    result['cases'][mode] = report
                except Exception:
                    if vm.process.poll() is None:
                        vm.screenshot('failure')
                    raise
                finally:
                    vm.close()
        for label in ('initial', 'moved', 'resized'):
            assert result['cases']['cpu'][label]['sha256'] == result['cases']['auto'][label]['sha256'], label
        for sequence in ('1', '2', '3', '4', '5'):
            assert (result['cases']['cpu']['resident_paint'][sequence]['sha256'] ==
                    result['cases']['auto']['resident_paint'][sequence]['sha256']), 'resident-' + sequence
        result['cpu_gpu_pixels_identical'] = True
        result['status'] = 'PASS'
    except Exception as error:
        result.update({'status': 'FAIL', 'error': str(error)})
        raise
    finally:
        result['source_image_unchanged'] = digest(args.image) == original
        result['build_inputs_unchanged'] = all(digest(args.binaries / name) == value
                                               for name, value in result['binaries'].items())
        (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    assert result['source_image_unchanged'] and result['build_inputs_unchanged']
    if not args.keep_images:
        for mode in ('cpu', 'auto'):
            (work / (mode + '.img')).unlink()
    print('PASS XAPI paint: CPU/VirGL pixels, device fills, login, move, resize and capture:', work)


if __name__ == '__main__':
    main()
