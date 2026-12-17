"""Normal Workstation CPU/GPU desktop acceptance through an owned RFB console.

Uses ordinary account login, desktop icon launch, window dragging/resizing and
capture. Protocol probe modules are removed only from disposable image copies.
This runner explicitly sends test keyboard/pointer events on the authenticated
connection to its own guest; complete messages serialize with frame requests.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time

from run_browser_qemu import ppm_to_png
from run_graphics2d_qemu import build_probe, copy_image, digest, make_png, records, run
from run_native_ext4_qemu import ROOT
from vmware_desktop_host import run_desktop
from tools.build_guard import require_unlocked


def snapshot_binaries(source_dir, destination_dir):
    """Copy one stable, nonempty build snapshot or fail before booting a VM."""
    snapshots = {}
    components = ('kernel.krl', 'graphics.sys', 'BOOTX64.efi')
    if (source_dir / 'gpu.sys').is_file():
        components += ('gpu.sys',)
    for name in components:
        source = source_dir / name
        destination = destination_dir / name
        before = source.stat()
        if before.st_size == 0:
            raise RuntimeError(f'Cannot snapshot empty build output: {source}')
        before_digest = digest(source)
        shutil.copyfile(source, destination)
        copied_digest = digest(destination)
        after = source.stat()
        after_digest = digest(source)
        if ((before.st_size, before.st_mtime_ns, before.st_ino) !=
                (after.st_size, after.st_mtime_ns, after.st_ino) or
                copied_digest != before_digest or copied_digest != after_digest):
            raise RuntimeError(f'Build output changed while snapshotting: {source}')
        shutil.copystat(source, destination)
        snapshots[name] = copied_digest
    return snapshots


class DesktopConsole:
    def __init__(self, observer, endpoint, serial, work):
        self.observer, self.serial_path, self.work = observer, serial, work
        self.input = observer.session
        self.timeline = []
        self.last_pointer = None

    def serial(self):
        value = self.serial_path.read_text(errors='replace') if self.serial_path.exists() else ''
        for marker in ('Page fault virtual address (cr2)', 'Kernel Panic', 'Undefined symbol:',
                       'Failed to process relocations:', 'GPU_PROBE_FAIL'):
            assert marker not in value, value[-12000:]
        return value

    def wait(self, predicate, seconds, label):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if predicate(self.serial()):
                return
            time.sleep(.1)
        self.capture('timeout-' + label)
        raise AssertionError('Timed out waiting for ' + label + ': ' + self.serial()[-5000:])

    def key(self, value):
        for down in (1, 0):
            self.input.send(struct.pack('>BBxxI', 4, down, value))
            time.sleep(.04)

    def pointer(self, x, y, buttons=0):
        if self.last_pointer:
            old_x, old_y = self.last_pointer
            distance = max(abs(x - old_x), abs(y - old_y))
            if distance > 8:
                steps = (distance + 7) // 8
                for i in range(1, steps):
                    self.pointer(old_x + (x - old_x) * i // steps, old_y + (y - old_y) * i // steps, buttons)
        self.input.send(struct.pack('>BBHH', 5, buttons, x, y))
        self.timeline.append({'pointer': [x, y], 'buttons': buttons, 'time_ns': time.monotonic_ns()})
        self.last_pointer = (x, y)
        time.sleep(.09)

    def click(self, x, y, double=False):
        self.pointer(x, y)
        for _ in range(2 if double else 1):
            self.pointer(x, y, 1)
            self.pointer(x, y)
            time.sleep(.15)

    def drag(self, start, end):
        self.pointer(*start)
        self.pointer(*start, 1)
        dx, dy = end[0] - start[0], end[1] - start[1]
        steps = max(1, (max(abs(dx), abs(dy)) + 7) // 8)
        for i in range(1, steps + 1):
            self.pointer(start[0] + dx * i // steps, start[1] + dy * i // steps, 1)
        self.pointer(*end)
        time.sleep(1)

    def capture(self, label):
        frame = self.observer.latest()
        assert frame, 'No native console frame'
        width, height, pixels = frame
        assert (width, height) == (1280, 768), (width, height)
        path = self.work / (label + '.ppm')
        path.write_bytes(f'P6\n{width} {height}\n255\n'.encode() + pixels)
        ppm_to_png(path, path.with_suffix('.png'))
        return frame

    def crop(self, label):
        # Locate the probe's opaque 32x22 rectangle in actual console pixels.
        # Its client origin follows from the probe's independently known (8,6)
        # coordinates, so no guest memory or fabricated GUI geometry is used.
        width, height, pixels = self.capture(label)
        stripe = bytes((200, 80, 30)) * 32
        offset = pixels.find(stripe)
        while offset >= 0:
            y, byte_x = divmod(offset, width * 3)
            x = byte_x // 3
            if byte_x % 3 == 0 and x >= 8 and y >= 6 and x + 312 <= width and y + 174 <= height and all(
                    pixels[((y + row) * width + x) * 3:((y + row) * width + x + 32) * 3] == stripe
                    for row in range(22)):
                left, top = x - 8, y - 6
                crop = b''.join(pixels[((top + row) * width + left) * 3:
                                      ((top + row) * width + left + 320) * 3] for row in range(180))
                (self.work / (label + '.rgb')).write_bytes(crop)
                return {'sha256': hashlib.sha256(crop).hexdigest(), 'client_origin': [left, top], 'bytes': len(crop)}
            offset = pixels.find(stripe, offset + 3)
        raise AssertionError('No complete pixel-probe rectangle in native console')

    def exercise(self, mode):
        self.wait(lambda value: 'Creating User Process. Process Name: login' in value, 180, 'login')
        time.sleep(3)
        self.capture('login')
        for character in 'framepass123':
            self.key(ord(character))
        self.key(0xff0d)
        self.wait(lambda value: 'graphics: desktop launch pid=' in value and 'graphics: dock launch attempt=' in value,
                  120, 'desktop')
        time.sleep(4)
        self.capture('desktop')
        # Exercise absolute-pointer bounds before sending deterministic desktop
        # coordinates. This also confirms that edge coordinates clamp cleanly.
        self.pointer(0, 0)
        self.pointer(1279, 767)
        self.pointer(0, 0)
        self.click(1160, 275, double=True)
        self.wait(lambda value: bool(records(value, 'G2D_QEMU_FRAME ')), 60, 'probe')
        time.sleep(2)
        result = {'initial': self.crop('initial')}
        left, top = result['initial']['client_origin']
        self.drag((left + 108, top - 15), (left + 198, top + 45))
        result['moved'] = self.crop('moved')
        assert result['moved']['client_origin'] != result['initial']['client_origin']
        left, top = result['moved']['client_origin']
        frame = records(self.serial(), 'G2D_QEMU_FRAME ')[-1]
        previous = frame['sequence']
        self.drag((left + frame['width'] + 8, top + frame['height'] + 16),
                  (left + frame['width'] + 78, top + frame['height'] + 56))
        self.wait(lambda value: records(value, 'G2D_QEMU_FRAME ')[-1]['sequence'] > previous, 60, 'resize')
        time.sleep(2)
        result['resized'] = self.crop('resized')
        left, top = result['resized']['client_origin']
        self.click(left + 300, top + 180)
        self.key(ord('c'))
        self.wait(lambda value: bool(records(value, 'G2D_QEMU_CAPTURE ')), 60, 'capture')
        result['capture'] = records(self.serial(), 'G2D_QEMU_CAPTURE ')[-1]
        assert result['capture']['status'] == 0
        value = self.serial()
        result['frames'] = records(value, 'G2D_QEMU_FRAME ')
        assert all(row['mismatches'] == 0 for row in result['frames'])
        if mode == 'auto':
            assert 'gpu desktop: initialize vendor=15ad device=405 status=0' in value
            assert 'gpu desktop: native frame visible width=1280 height=768' in value
            match = re.search(r'gpu desktop: composition frame=(\d+) device_commands=(\d+) cpu_commands=(\d+)', value)
            assert match and int(match[2]) > 0 and int(match[3]) == 0
            result['first_gpu_frame'] = list(map(int, match.groups()))
            assert 'CPU display recovery' not in value
        else:
            assert 'gpu desktop: initialize' not in value
        return result

    def close(self):
        (self.work / 'input.json').write_text(json.dumps(self.timeline, indent=2) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--binaries', type=Path, default=ROOT / 'out')
    parser.add_argument('--mode', choices=('cpu', 'auto', 'both'), default='both')
    parser.add_argument('--vmrun', type=Path, default=Path('/mnt/c/Program Files (x86)/VMware/VMware Workstation/vmrun.exe'))
    args = parser.parse_args()
    require_unlocked(ROOT)
    work = args.artifact_dir.resolve()
    work.mkdir(mode=0o700)
    original = digest(args.image)
    binary_hashes = snapshot_binaries(args.binaries, work)
    probe = build_probe(work)
    make_png(work / 'alpha.png')
    (work / 'icons.dat').write_bytes(struct.pack('<III256si', 0x49434f4e, 1, 1, b'g2d-probe.elf', 62))
    result = {'status': 'RUNNING', 'source_image_sha256': original,
              'binaries': binary_hashes,
              'cpu_gpu_comparison': args.mode == 'both'}
    try:
        for mode in (('cpu', 'auto') if args.mode == 'both' else (args.mode,)):
            folder = work / mode
            folder.mkdir()
            disk = folder / 'system.img'
            copy_image(args.image, disk)
            volume = str(disk) + '@@1048576'
            if 'gpu.sys' in binary_hashes:
                run('mcopy', '-o', '-i', volume, work / 'gpu.sys', '::/system/mod/gpu.sys')
            for name, target in (('kernel.krl', '::/system/kernel.krl'), ('graphics.sys', '::/system/mod/graphics.sys'),
                                  ('BOOTX64.efi', '::/EFI/BOOT/BOOTX64.EFI'), ('alpha.png', '::/system/resources/g2d-alpha.png'),
                                  ('icons.dat', '::/users/g2duser/desktop_icons.dat')):
                run('mcopy', '-o', '-i', volume, work / name, target)
            run('mcopy', '-o', '-i', volume, probe, '::/users/g2duser/desktop/g2d-probe.elf')
            for directory in ('::/config', '::/config/graphics'):
                subprocess.run(['mmd', '-i', volume, directory], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            (folder / 'backend.conf').write_text(mode + '\n')
            run('mcopy', '-o', '-i', volume, folder / 'backend.conf', '::/config/graphics/backend.conf')
            for module in ('gpu-probe.sys', 'g2d-test.sys'):
                subprocess.run(['mdel', '-i', volume, '::/system/mod/' + module],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

            def exercise(observer, endpoint, serial):
                console = DesktopConsole(observer, endpoint, serial, folder)
                try:
                    return console.exercise(mode)
                except Exception:
                    console.capture('failure')
                    raise
                finally:
                    console.close()
            result[mode] = run_desktop(folder, disk, args.vmrun, exercise)
        if args.mode == 'both':
            for label in ('initial', 'moved', 'resized'):
                assert result['cpu'][label]['sha256'] == result['auto'][label]['sha256'], label
        result['status'] = 'PASS'
    except Exception as error:
        result['status'], result['error'] = 'FAIL', str(error)
        raise
    finally:
        result['source_image_unchanged'] = digest(args.image) == original
        (work / 'result.json').write_text(json.dumps(result, indent=2, ensure_ascii=False) + '\n')
    assert result['source_image_unchanged']
    print('PASS ordinary VMware desktop with native output; CPU/GPU comparison=' + str(result['cpu_gpu_comparison']), work)


if __name__ == '__main__':
    main()
