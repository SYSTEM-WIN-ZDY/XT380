"""Collect GFXPERF stage timings in owned Workstation CPU/auto desktop guests.

Runs the ordinary application through login, desktop icons, its NV permission
dialog and RFB keyboard/pointer input. Results are guest wall times, not input
latency or physical display timestamps. Only disposable image copies change.
"""
import argparse
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time

from run_graphics2d_qemu import copy_image, digest, run
from run_graphics_desktop_vmware import DesktopConsole, snapshot_binaries
from run_graphics_perf_qemu import result_block
from run_native_ext4_qemu import ROOT
from vmware_desktop_host import run_desktop
from tools.build_guard import require_unlocked


class PerfConsole(DesktopConsole):
    def approve_permission(self):
        frame = self.observer.latest()
        if not frame or frame[:2] != (1280, 768):
            return False
        width, _, pixels = frame

        def pixel(x, y):
            return pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]

        green, red = pixel(300, 640), pixel(800, 640)
        visible = green[1] > green[0] + 30 and green[1] > green[2] + 15 and red[0] > red[1] + 30
        if visible:
            self.capture('permission')
            self.click(400, 646)
            time.sleep(.5)
        return visible

    def panel_origin(self):
        # Identify the application's opaque client background in the actual
        # console pixels. Check both margins rather than one uninterrupted row:
        # the pointer over the title may extend into the client background.
        frame = self.observer.latest()
        assert frame, 'No native console frame'
        width, height, pixels = frame
        stripe = bytes((242, 245, 250)) * 100
        for y in range(30, height - 30):
            row = pixels[y * width * 3:(y + 1) * width * 3]
            offset = row.find(stripe)
            if (offset >= 0 and offset % 3 == 0 and
                    row[offset + 840 * 3:offset + 940 * 3] == stripe):
                return offset // 3, y
        raise AssertionError('No complete GFXPERF client background in console')

    def exercise_perf(self, mode, cases, enable_3d=True):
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
        self.click(1160, 275, double=True)
        result = {'cases': {}}
        next_consent = 0.0

        def ready(case):
            nonlocal next_consent
            if result_block(self.serial(), case) is not None:
                return True
            if time.monotonic() >= next_consent:
                self.approve_permission()
                next_consent = time.monotonic() + 3
            return False

        for index, case in enumerate(['full'] + [case for case in cases if case != 'full']):
            drag_geometry = None
            if index:
                x, y = self.panel_origin()
                self.click(x + 120, y - 15)
                self.key(ord({'open': 'o', 'move': 'm', 'drag': 'd'}[case]))
                if case == 'drag':
                    time.sleep(2)
                    self.drag((x + 180, y - 15), (x + 260, y + 17))
                    moved = self.panel_origin()
                    assert all(abs(value - expected) <= 2 for value, expected in zip(moved, (x + 80, y + 32))), moved
                    self.drag((x + 260, y + 17), (x + 180, y - 15))
                    returned = self.panel_origin()
                    assert all(abs(value - expected) <= 2 for value, expected in zip(returned, (x, y))), returned
                    drag_geometry = {'before': [x, y], 'moved': list(moved), 'returned': list(returned)}
            self.wait(lambda value: ready(case), 240, case)
            block = result_block(self.serial(), case)
            (self.work / (case + '.txt')).write_text(block.group(0) + '\n')
            assert block.group(1) == 'DONE', block.group(0)
            assert 'size=1280x768' in block.group(0), block.group(0)
            rows = {}
            for row in block.group(2).splitlines():
                fields = row.split()
                if len(fields) == 7 and fields[1].isdigit():
                    rows[fields[0]] = dict(zip(('samples', 'average_ms', 'p95_upper_ms', 'max_ms', 'KiB',
                                               'failures_unfinished'), fields[1:]))
            assert len(rows) == 17, 'Missing stage records: ' + repr(rows)
            assert int(rows['snapshot']['samples']) > 0 and int(rows['cpu-publish']['samples']) > 0, rows
            assert all(value['failures_unfinished'] == '0/0' for key, value in rows.items()
                       if key in ('snapshot', 'compose-wall', 'cpu-publish')), rows
            commands = re.search(r'device=(\d+) cpu=(\d+)', block.group(0))
            assert commands, block.group(0)
            time.sleep(2)
            self.capture(case + '-result')
            result['cases'][case] = {'rows': rows, 'device_commands': int(commands[1]),
                                     'cpu_commands': int(commands[2]),
                                     'stages_with_failures_or_unfinished': {
                                         key: value['failures_unfinished'] for key, value in rows.items()
                                         if value['failures_unfinished'] != '0/0'}}
            if drag_geometry:
                result['cases'][case]['drag_geometry'] = drag_geometry
            (self.work / 'cases.json').write_text(json.dumps(result, indent=2) + '\n')
            print(f'{mode}/{case}: complete, compose={rows["compose-wall"]["average_ms"]} ms, '
                  f'present={rows["present-fence"]["average_ms"]} ms', flush=True)
        serial = self.serial()
        if mode == 'auto' and enable_3d:
            assert 'gpu desktop: native frame visible width=1280 height=768' in serial
            assert 'CPU display recovery' not in serial
            assert all(case['device_commands'] > 0 for case in result['cases'].values())
        elif mode == 'auto':
            assert 'gpu desktop: CPU display recovery status=0' in serial
            assert 'gpu desktop: CPU recovery frame visible width=1280 height=768' in serial
            assert 'gpu desktop: native frame visible' not in serial
            assert all(case['device_commands'] == 0 for case in result['cases'].values())
        else:
            assert 'gpu desktop: initialize' not in serial
        return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--binaries', type=Path, required=True)
    parser.add_argument('--mode', choices=('cpu', 'auto', 'both'), default='both')
    parser.add_argument('--disable-3d', action='store_true',
                        help='Cold-boot the private VM with VMware 3D disabled; auto must use CPU recovery')
    parser.add_argument('--cases', nargs='+', choices=('full', 'open', 'move', 'drag'),
                        default=['full', 'open', 'move', 'drag'])
    parser.add_argument('--vmrun', type=Path,
                        default=Path('/mnt/c/Program Files (x86)/VMware/VMware Workstation/vmrun.exe'))
    args = parser.parse_args()
    require_unlocked(ROOT)
    work = args.artifact_dir.resolve()
    work.mkdir(mode=0o700)
    original = digest(args.image)
    hashes = snapshot_binaries(args.binaries, work)
    before = digest(args.binaries / 'gfxperf.elf')
    shutil.copyfile(args.binaries / 'gfxperf.elf', work / 'gfxperf.elf')
    assert digest(work / 'gfxperf.elf') == before == digest(args.binaries / 'gfxperf.elf')
    hashes['gfxperf.elf'] = before
    (work / 'icons.dat').write_bytes(struct.pack('<III256si', 0x49434f4e, 1, 1, b'gfxperf.elf', 62))
    result = {'status': 'RUNNING', 'source_image_sha256': original, 'binaries': hashes,
              'geometry': [1280, 768], 'vcpus': 4, 'memory_mib': 1024,
              'vmware_3d_enabled': not args.disable_3d,
              'timing_scope': 'guest elapsed stage times; no photon or input latency measurement'}
    try:
        for mode in (('cpu', 'auto') if args.mode == 'both' else (args.mode,)):
            folder = work / mode
            folder.mkdir()
            disk = folder / 'system.img'
            copy_image(args.image, disk)
            volume = str(disk) + '@@1048576'
            if 'gpu.sys' in hashes:
                run('mcopy', '-o', '-i', volume, work / 'gpu.sys', '::/system/mod/gpu.sys')
            for name, target in (('kernel.krl', '::/system/kernel.krl'),
                                 ('graphics.sys', '::/system/mod/graphics.sys'),
                                 ('BOOTX64.efi', '::/EFI/BOOT/BOOTX64.EFI'),
                                 ('gfxperf.elf', '::/users/g2duser/desktop/gfxperf.elf'),
                                 ('icons.dat', '::/users/g2duser/desktop_icons.dat')):
                run('mcopy', '-o', '-i', volume, work / name, target)
            for directory in ('::/config', '::/config/graphics'):
                subprocess.run(['mmd', '-i', volume, directory], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            (folder / 'backend.conf').write_text(mode + '\n')
            run('mcopy', '-o', '-i', volume, folder / 'backend.conf', '::/config/graphics/backend.conf')
            for module in ('gpu-probe.sys', 'g2d-test.sys'):
                subprocess.run(['mdel', '-i', volume, '::/system/mod/' + module],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

            def exercise(observer, endpoint, serial):
                console = PerfConsole(observer, endpoint, serial, folder)
                try:
                    return console.exercise_perf(mode, args.cases, not args.disable_3d)
                except Exception:
                    console.capture('failure')
                    raise
                finally:
                    console.close()

            result[mode] = run_desktop(folder, disk, args.vmrun, exercise, enable_3d=not args.disable_3d)
        result['status'] = 'COMPLETE'
    except Exception as error:
        result.update(status='FAIL', error=str(error))
        raise
    finally:
        result['source_image_unchanged'] = digest(args.image) == original
        (work / 'result.json').write_text(json.dumps(result, indent=2, ensure_ascii=False) + '\n')
    assert result['source_image_unchanged']
    print('Collected GFXPERF stage diagnostics:', work)


if __name__ == '__main__':
    main()
