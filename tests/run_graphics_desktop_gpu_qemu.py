"""Compare the normal CPU and automatically accelerated VirGL desktops.

Both boots use the same production module and matched binaries, ordinary login,
desktop icons, input, drag/resize and native capture. Only owned image clones
receive the backend selection and stock XAPI pixel probe. GL captures read the
PID-owned realized window; the QEMU CPU DisplaySurface is not evidence of GL output.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time

from run_browser_qemu import ppm_to_png
from run_graphics2d_qemu import RenderVM, build_probe, copy_image, digest, exercise, make_png, run
from run_native_ext4_qemu import ROOT
from tools.build_guard import require_unlocked
from x11_window_capture import capture_pid


class DesktopVM(RenderVM):
    def __init__(self, folder, image, module, *, device='virgl', memory_mib=1024, gpu_interface='vga',
                 accel='tcg', gl_profile='on', runtime_dir=None):
        self.native_gl = device == 'virgl'
        super().__init__(folder, image, module, native_gl=self.native_gl, native_2d=not self.native_gl,
                         memory_mib=memory_mib, gpu_interface=gpu_interface, accel=accel, gl_profile=gl_profile,
                         runtime_dir=runtime_dir)

    def move_to(self, x, y):
        if self.observer is None:
            self.window_state()
        for _ in range(200):
            current = self.observer.read_pointer(self)
            assert current['available'], current
            dx, dy = x - current['x'], y - current['y']
            if abs(dx) <= 1 and abs(dy) <= 1:
                return
            self.monitor(f'mouse_move {max(-16, min(16, dx))} {max(-16, min(16, dy))}')
            # Wait for the ordinary input worker to consume this relative step.
            # Repeated stale feedback otherwise queues an overshoot on slow GL
            # controls and does not represent the requested drag trajectory.
            deadline = time.monotonic() + 2
            while time.monotonic() < deadline:
                time.sleep(.03)
                observed = self.observer.read_pointer(self)
                if observed['available'] and (observed['x'], observed['y']) != (current['x'], current['y']):
                    self.timeline.append({'pointer': observed, 'target': [x, y]})
                    break
        raise AssertionError('mouse failed to reach target with acknowledged relative steps')

    def screenshot(self, name):
        if not self.native_gl:
            return super().screenshot(name)
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            result = capture_pid(self.process.pid)
            if result:
                width, height, pixels, window = result
                assert (width, height) == (1280, 768), (width, height)
                if name.startswith('probe-'):
                    # Geometry publication can precede asynchronous scanout.
                    # Wait for the independently known opaque probe rectangle
                    # at the final ordinary-window position, then compare the
                    # entire crop. Do not compare intermediate drag frames.
                    state = self.window_state()
                    if not state['available']:
                        time.sleep(.05)
                        continue
                    window = next(row for row in state['windows']
                                  if 'G2D Render Regression' in row['title'])
                    geometry = window['geometry']
                    xx, yy = geometry['bx'] + 20, geometry['by'] + 33
                    stripe = bytes((200, 80, 30)) * 32
                    if not all(pixels[((yy + row) * width + xx) * 3:
                                      ((yy + row) * width + xx + 32) * 3] == stripe for row in range(22)):
                        time.sleep(.05)
                        continue
                path = self.work / (name + '.ppm')
                path.write_bytes(f'P6\n{width} {height}\n255\n'.encode() + pixels)
                ppm_to_png(path, path.with_suffix('.png'))
                return path
            time.sleep(.1)
        raise AssertionError('No realized PID-owned GL desktop window')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True, help='owned g2duser/framepass123 authenticated fixture')
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--binaries', type=Path, default=ROOT / 'out')
    parser.add_argument('--full', action='store_true', help='also verify fifteen windows/control center in each mode')
    parser.add_argument('--memory-mib', type=int, default=1024, help='guest RAM, recorded in the result (default: 1024)')
    parser.add_argument('--gpu-interface', choices=('vga', 'pci'), default='vga',
                        help='VirtIO VGA frontend or standalone GPU PCI interface; both retain the selected backend')
    parser.add_argument('--mode', choices=('both', 'cpu', 'auto'), default='both')
    parser.add_argument('--device', choices=('virgl', 'basic'), default='virgl',
                        help='basic verifies CPU-rendered native display fallback without any VirGL feature')
    parser.add_argument('--reference-result', type=Path,
                        help='reuse a completed CPU result only when source image and all matched binary hashes agree')
    args = parser.parse_args()
    if not 512 <= args.memory_mib <= 16384:
        parser.error('--memory-mib must be between 512 and 16384')
    require_unlocked(ROOT)
    work = args.artifact_dir.resolve()
    work.mkdir(mode=0o700)
    original = digest(args.image)
    components = ('kernel.krl', 'graphics.sys', 'BOOTX64.efi')
    if (args.binaries / 'gpu.sys').is_file():
        components += ('gpu.sys',)
    for name in components:
        shutil.copy2(args.binaries / name, work / name)
    probe = build_probe(work)
    make_png(work / 'alpha.png')
    (work / 'icons.dat').write_bytes(struct.pack('<III256si', 0x49434f4e, 1, 1, b'g2d-probe.elf', 62))
    results = {'status': 'RUNNING', 'source_image_sha256': original,
               'binaries': {name: digest(work / name) for name in components},
               'gl_environment': {name: os.environ[name] for name in
                                  ('LIBGL_ALWAYS_SOFTWARE', 'GALLIUM_DRIVER', 'MESA_LOADER_DRIVER_OVERRIDE')
                                  if name in os.environ}, 'cpu_gpu_comparison': args.mode == 'both',
               'device_mode': args.device, 'memory_mib': args.memory_mib, 'full_desktop': args.full,
               'gpu_interface': args.gpu_interface}
    if args.reference_result:
        assert args.mode == 'auto', '--reference-result requires --mode auto'
        reference = json.loads(args.reference_result.read_text())
        assert reference['status'] == 'PASS'
        assert reference.get('memory_mib', 1024) == args.memory_mib
        assert reference.get('gpu_interface', 'vga') == args.gpu_interface
        assert not args.full or reference['cpu'].get('full_desktop_acceptance')
        assert reference['source_image_sha256'] == original and reference['binaries'] == results['binaries']
        assert reference.get('device_mode', 'virgl') == args.device
        assert reference['cpu']['capture']['status'] == 0 and reference['cpu']['frames'] and all(
            row['mismatches'] == 0 for row in reference['cpu']['frames'])
        results['cpu'] = reference['cpu']
        results['cpu_gpu_comparison'] = True
        results['reference_result_sha256'] = digest(args.reference_result)
    try:
        for mode in (('cpu', 'auto') if args.mode == 'both' else (args.mode,)):
            image = work / (mode + '.img')
            copy_image(args.image, image)
            volume = str(image) + '@@1048576'
            if 'gpu.sys' in components:
                run('mcopy', '-o', '-i', volume, work / 'gpu.sys', '::/system/mod/gpu.sys')
            for name, destination in (('kernel.krl', '::/system/kernel.krl'),
                                      ('graphics.sys', '::/system/mod/graphics.sys'),
                                      ('BOOTX64.efi', '::/EFI/BOOT/BOOTX64.EFI'),
                                      ('alpha.png', '::/system/resources/g2d-alpha.png'),
                                      ('icons.dat', '::/users/g2duser/desktop_icons.dat')):
                run('mcopy', '-o', '-i', volume, work / name, destination)
            run('mcopy', '-o', '-i', volume, probe, '::/users/g2duser/desktop/g2d-probe.elf')
            for directory in ('::/config', '::/config/graphics'):
                subprocess.run(['mmd', '-i', volume, directory], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            (work / 'backend.conf').write_text(mode + '\n')
            run('mcopy', '-o', '-i', volume, work / 'backend.conf', '::/config/graphics/backend.conf')
            for module in ('gpu-probe.sys', 'g2d-test.sys'):
                subprocess.run(['mdel', '-i', volume, '::/system/mod/' + module],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            vm = DesktopVM(work / mode, image, work / 'graphics.sys', device=args.device, memory_mib=args.memory_mib,
                           gpu_interface=args.gpu_interface)
            try:
                results[mode] = exercise(vm, args.full)
                serial = vm.serial()
                if mode == 'auto':
                    if args.device == 'virgl':
                        assert 'gpu desktop: initialize vendor=1af4 device=1050 status=0' in serial
                        assert 'gpu desktop: native frame visible width=1280 height=768' in serial
                        match = re.search(r'gpu desktop: composition frame=(\d+) device_commands=(\d+) cpu_commands=(\d+)', serial)
                        assert match and int(match[2]) > 0 and int(match[3]) == 0, serial[-12000:]
                        results[mode]['first_gpu_frame'] = dict(zip(('frame', 'device_commands', 'cpu_commands'), map(int, match.groups())))
                        assert 'CPU display recovery' not in serial
                    else:
                        assert 'gpu desktop: initialize vendor=1af4 device=1050 status=-2' in serial
                        assert 'gpu desktop: CPU display recovery status=0' in serial
                        assert 'gpu desktop: composition' not in serial
                        results[mode]['cpu_display_fallback'] = True
                else:
                    assert 'gpu desktop: initialize' not in serial
            except Exception:
                if vm.process.poll() is None:
                    vm.screenshot('failure')
                raise
            finally:
                vm.close()
        if results['cpu_gpu_comparison']:
            for label in ('initial', 'moved', 'resized'):
                assert results['cpu'][label]['sha256'] == results['auto'][label]['sha256'], label
        results['status'] = 'PASS'
    except Exception as error:
        results['status'] = 'FAIL'
        results['error'] = str(error)
        raise
    finally:
        results['source_image_unchanged'] = digest(args.image) == original
        (work / 'result.json').write_text(json.dumps(results, ensure_ascii=False, indent=2) + '\n')
    assert results['source_image_unchanged']
    print('PASS ordinary desktop: drag/resize/capture, native window observation; CPU/GPU comparison=' +
          str(results['cpu_gpu_comparison']), work)


if __name__ == '__main__':
    main()
