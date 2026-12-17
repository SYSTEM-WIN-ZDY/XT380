"""Run the unchanged GFXPERF application through ordinary desktop icons/input.

Uses a disposable copy of an authenticated g2duser/framepass123 FAT fixture.
QEMU CPU/basic-VirtIO validation does not measure or emulate Intel performance.
"""
import argparse
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time

from run_graphics2d_qemu import RenderVM, copy_image, digest, run
from run_native_ext4_qemu import ROOT
from tools.build_guard import require_unlocked


def result_block(serial, case):
    serial = re.sub(r'\[xapi-serial task=gfxperf ptr=0x[0-9a-fA-F]+\] ?', '', serial)
    expression = rf'GFXPERF case={case} status=(\w+)[^\n]*\n(.*?)GFXPERF END:[^\n]*'
    matches = list(re.finditer(expression, serial, re.S))
    return matches[-1] if matches else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', required=True, type=Path)
    parser.add_argument('--artifact-dir', required=True, type=Path)
    parser.add_argument('--binaries', type=Path, default=ROOT / 'out')
    parser.add_argument('--backend', choices=('cpu', 'auto'), default='cpu')
    parser.add_argument('--device', choices=('vga', 'basic'), default='vga')
    parser.add_argument('--memory-mib', type=int, default=1024)
    parser.add_argument('--cases', nargs='+', choices=('full', 'open', 'move', 'drag', 'gpu'),
                        default=['full', 'open', 'move', 'drag'])
    args = parser.parse_args()
    require_unlocked(ROOT)
    work = args.artifact_dir.resolve()
    work.mkdir(mode=0o700)
    source_hash = digest(args.image)
    image = work / 'guest.img'
    copy_image(args.image, image)
    hashes = {}
    volume = str(image) + '@@1048576'
    components = [('kernel.krl', '::/system/kernel.krl'),
                  ('graphics.sys', '::/system/mod/graphics.sys'),
                  ('BOOTX64.efi', '::/EFI/BOOT/BOOTX64.EFI'),
                  ('gfxperf.elf', '::/users/g2duser/desktop/gfxperf.elf')]
    if (args.binaries / 'gpu.sys').is_file():
        components.append(('gpu.sys', '::/system/mod/gpu.sys'))
    for name, target in components:
        shutil.copy2(args.binaries / name, work / name)
        hashes[name] = digest(work / name)
        assert hashes[name] == digest(args.binaries / name), 'build changed during snapshot'
        run('mcopy', '-o', '-i', volume, work / name, target)
    (work / 'icons.dat').write_bytes(struct.pack('<III256si', 0x49434f4e, 1, 1, b'gfxperf.elf', 62))
    run('mcopy', '-o', '-i', volume, work / 'icons.dat', '::/users/g2duser/desktop_icons.dat')
    for path in ('::/config', '::/config/graphics'):
        subprocess.run(['mmd', '-D', 's', '-i', volume, path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    listed = subprocess.check_output(['mdir', '-b', '-i', volume, '::/system/mod'], text=True)
    for target in listed.splitlines():
        module = args.binaries / target.rsplit('/', 1)[-1]
        if module.name not in hashes and module.is_file():
            run('mcopy', '-o', '-i', volume, module, target)
    (work / 'backend.conf').write_text(args.backend + '\n')
    run('mcopy', '-o', '-i', volume, work / 'backend.conf', '::/config/graphics/backend.conf')
    for module in ('gpu-probe.sys', 'g2d-test.sys'):
        subprocess.run(['mdel', '-i', volume, '::/system/mod/' + module],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    result = {'status': 'RUNNING', 'backend': args.backend, 'device': args.device,
              'binaries': hashes, 'source_image_sha256': source_hash, 'cases': {},
              'intel_hardware_tested': False}
    vm = None
    try:
        vm = RenderVM(work / 'vm', image, work / 'graphics.sys',
                      native_2d=args.device == 'basic', memory_mib=args.memory_mib)
        vm.login()
        if args.backend == 'auto' and args.device == 'basic':
            vm.wait(lambda: 'gpu desktop: CPU display recovery status=0' in vm.healthy(), 60, 'native-cpu-output')
        vm.click(1160, 275, double=True)
        # The production runtime requests NV for /dev/gfxperf. Exercise the
        # ordinary consent dialog, without pregranting guest permissions.
        next_consent = 0.0

        def ready(case):
            nonlocal next_consent
            if result_block(vm.healthy(), case) is not None:
                return True
            if time.monotonic() >= next_consent:
                vm.approve_permission()
                next_consent = time.monotonic() + 3
            return False
        # Default launch starts full. Other cases run by the application's
        # existing key handler; no debug syscall or guest state is injected.
        cases = ['full'] + [case for case in args.cases if case != 'full']
        for index, case in enumerate(cases):
            if index:
                state = None

                def window_ready():
                    nonlocal state
                    state = vm.window_state()
                    assert state['available'] or any(
                        'window lifetime gate is busy' in item for item in state.get('diagnostics', [])), state
                    return state['available']

                # A stopped CPU may own the lifetime gate at the observation
                # instant. Resume and retry that observation, with a deadline.
                vm.wait(window_ready, 10, 'gfxperf-window-state')
                panel = next(row for row in state['windows'] if 'GFXPERF' in row['title'])
                geometry = panel['geometry']
                vm.click(geometry['bx'] + 120, geometry['by'] + 14)
                vm.key({'open': 'o', 'move': 'm', 'drag': 'd', 'gpu': 'g'}[case])
                if case == 'drag':
                    time.sleep(2)
                    vm.drag((geometry['bx'] + 180, geometry['by'] + 14),
                            (geometry['bx'] + 260, geometry['by'] + 46))
            vm.wait(lambda: ready(case), 240, case)
            block = result_block(vm.healthy(), case)
            assert block.group(1) == 'DONE', block.group(0)
            if case == 'gpu':
                assert re.search(r'GFXPERF COLD_PAINT token=[1-9]\d* client_pixels=99840 mismatches=0',
                                 block.group(0)), block.group(0)
                assert ('GFXPERF GPU step=complete frames=3 moved=1 client_pixels=99840 mismatches=0'
                        in block.group(0)), block.group(0)
            time.sleep(2)
            screenshot = vm.screenshot(case + '-result')
            rows = {}
            for row in block.group(2).splitlines():
                fields = row.split()
                if len(fields) != 7 or not fields[1].isdigit():
                    continue
                rows[fields[0]] = dict(zip(('samples', 'average_ms', 'p95_upper_ms', 'max_ms', 'KiB',
                                           'failures_unfinished'), fields[1:]))
            assert int(rows['snapshot']['samples']) > 0 and int(rows['cpu-publish']['samples']) > 0, rows
            assert len(rows) == 17, 'Missing performance stages: ' + repr(rows)
            assert int(rows['app-call']['samples']) > 0, 'No handled graphics syscall samples'
            assert all(int(value['failures_unfinished'].split('/')[0]) == 0 for key, value in rows.items()
                       if key in ('app-call', 'snapshot', 'compose-wall', 'cpu-publish', 'fbdev-copy')), rows
            assert 'size=1280x768' in block.group(0), block.group(0)
            (work / (case + '.txt')).write_text(block.group(0) + '\n')
            result['cases'][case] = {'status': 'PASS', 'rows': rows, 'screenshot': str(screenshot.with_suffix('.png'))}
        assert 'GFXPERF SMOKE FAIL' not in vm.healthy()
        result['status'] = 'PASS'
    except Exception as error:
        result.update(status='FAIL', error=str(error))
        if vm and vm.process.poll() is None:
            vm.screenshot('failure')
        raise
    finally:
        if vm:
            vm.close()
        result['source_image_unchanged'] = digest(args.image) == source_hash
        (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    assert result['source_image_unchanged']
    print('PASS GFXPERF real app, desktop launch, fullscreen/window/movement and CPU output:', work)


if __name__ == '__main__':
    main()
