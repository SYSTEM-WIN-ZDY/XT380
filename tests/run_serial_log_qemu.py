"""Verify login-before-reading and previous-boot preservation on disposable FAT images.

Requires an authenticated g2duser/framepass123 graphics fixture. The serial log
is harvested only after stopping the owned QEMU instance; the source disk and
the binaries remain read-only inputs. QEMU basic VirtIO has no Intel GPU.
"""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import time

from run_graphics2d_qemu import RenderVM, copy_image, digest, run
from run_native_ext4_qemu import ROOT
from tools.build_guard import require_unlocked


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', required=True, type=Path)
    parser.add_argument('--binaries', required=True, type=Path)
    parser.add_argument('--artifact-dir', required=True, type=Path)
    args = parser.parse_args()
    require_unlocked(ROOT)
    work = args.artifact_dir.resolve()
    work.mkdir(mode=0o700)
    original_hash = digest(args.image)
    image = work / 'guest.img'
    copy_image(args.image, image)
    volume = str(image) + '@@1048576'
    binaries = work / 'binaries'
    binaries.mkdir()
    hashes = {}
    components = [('kernel.krl', '::/system/kernel.krl'),
                  ('graphics.sys', '::/system/mod/graphics.sys'),
                  ('BOOTX64.efi', '::/EFI/BOOT/BOOTX64.EFI')]
    if (args.binaries / 'gpu.sys').is_file():
        components.append(('gpu.sys', '::/system/mod/gpu.sys'))
    for name, target in components:
        shutil.copy2(args.binaries / name, binaries / name)
        hashes[name] = digest(binaries / name)
        run('mcopy', '-o', '-i', volume, binaries / name, target)
    # Keep all other existing module binaries matched to this isolated kernel.
    listed = subprocess.check_output(['mdir', '-b', '-i', volume, '::/system/mod'], text=True)
    for target in listed.splitlines():
        artifact = args.binaries / target.rsplit('/', 1)[-1]
        if artifact.name not in hashes and artifact.is_file():
            run('mcopy', '-o', '-i', volume, artifact, target)
    for path in ('::/config', '::/config/graphics'):
        subprocess.run(['mmd', '-D', 's', '-i', volume, path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    (work / 'backend.conf').write_text('auto\n')
    run('mcopy', '-o', '-i', volume, work / 'backend.conf', '::/config/graphics/backend.conf')
    results = {'status': 'RUNNING', 'binaries': hashes, 'source_image_sha256': original_hash, 'boots': []}
    try:
        for index in range(3):
            folder = work / ('boot-' + str(index + 1))
            vm = RenderVM(folder, image, binaries / 'graphics.sys', native_2d=True)
            try:
                vm.login()
                vm.wait(lambda: 'serial log: capture file=/var/log/xj380/serial-current.log' in vm.healthy(),
                        60, 'serial-file-start')
                vm.wait(lambda: 'gpu desktop: initialize vendor=1af4 device=1050 status=-2' in vm.healthy(),
                        60, 'gpu-admission-log')
                time.sleep(3)
                vm.screenshot('desktop-with-file-logging')
            finally:
                vm.close()
            current = folder / 'serial-current.log'
            run('mcopy', '-i', volume, '::/var/log/xj380/serial-current.log', current)
            text = current.read_text(errors='replace')
            # VFS startup happens before the file worker or GUI exists.
            for marker in ('BOOT: device_manager_init begin', 'BOOT: vfs_init begin',
                           'gpu desktop: backend policy=auto source=config',
                           'gpu desktop: init step=virgl-initialize status=-2',
                           'gpu desktop: initialize vendor=1af4 device=1050 status=-2',
                           'graphics: desktop launch pid='):
                assert marker in text, ('missing guest file marker', marker, str(current))
            assert len(text) <= 16 * 1024 * 1024
            assert '[serial file: dropped' not in text, 'unexpected capture loss on this boot'
            row = {'boot': index + 1, 'bytes': current.stat().st_size, 'sha256': digest(current),
                   'early_boot_retained': True, 'gpu_reason_retained': True, 'normal_login': True}
            if index:
                previous = folder / 'serial-previous.log'
                run('mcopy', '-i', volume, '::/var/log/xj380/serial-previous.log', previous)
                assert digest(previous) == results['boots'][-1]['sha256'], 'previous boot differs'
                row['previous_boot_identical'] = True
            results['boots'].append(row)
        assert digest(args.image) == original_hash, 'source image changed'
        results['status'] = 'PASS'
        results['source_image_unchanged'] = True
    except Exception as error:
        results['status'] = 'FAIL'
        results['error'] = str(error)
        raise
    finally:
        (work / 'result.json').write_text(json.dumps(results, indent=2) + '\n')
    print('PASS three normal logins, early boot/GPU log files and byte-identical previous boot:', work)


if __name__ == '__main__':
    main()
