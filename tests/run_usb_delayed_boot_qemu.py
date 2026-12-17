# SPDX-License-Identifier: Apache-2.0
"""Exercise late USB discovery after real firmware boot, using product kernels.

The firmware reads the USB normally. QMP removes it after kernel entry and
reattaches it only after native discovery has begun. All disk writes are to
private image clones; the input image and an internal decoy must stay intact.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import time

from run_usb_desktop_qemu import USBDesktop, digest
from run_bound_root_qemu import marker_disk
from tools.build_guard import require_unlocked
from tools.make_usb_image import gpt

ROOT = Path(__file__).resolve().parents[1]


def wait_raw(vm, predicate, label, timeout=150):
    began = time.monotonic()
    entered = False
    while time.monotonic() - began < timeout and vm.process.poll() is None:
        text = vm.serial.read_text(errors='replace') if vm.serial.exists() else ''
        assert 'Page fault virtual address (cr2)' not in text
        if predicate(text):
            return text
        if not entered and time.monotonic() - began > 8:
            vm.monitor('sendkey ret')
            entered = True
        time.sleep(.001)
    raise AssertionError(label + '\n' + text[-5000:])


def run_case(image, binaries, work, baseline=False, absent=False):
    work.mkdir()
    original = digest(image)
    disk = work / 'portable-8GiB.img'
    subprocess.run(['cp', '--reflink=auto', '--sparse=always', str(image), str(disk)], check=True)
    with disk.open('r+b') as stream:
        stream.truncate(8 << 30)
    internal = marker_disk(work, binaries / 'kernel.krl')
    internal_hash = digest(internal)
    variables = work / 'vars.fd'
    shutil.copyfile('/usr/share/OVMF/OVMF_VARS_4M.fd', variables)
    vm = USBDesktop(work / 'vm', disk, internal, Path('/usr/share/OVMF/OVMF_CODE_4M.fd'), variables, True)
    report = {'status': 'RUNNING', 'baseline': baseline, 'never_reattach': absent,
              'image_sha256': original, 'physical_usb_bytes': disk.stat().st_size,
              'generic_storage_path': True, 'test_kernel': False, 'iso_attached': False}
    try:
        vm.connect()
        # This message is emitted by the product kernel after ExitBootServices,
        # while IDT/APIC/memory initialization still precedes native storage.
        wait_raw(vm, lambda text: 'Initializing IDT...' in text, 'kernel entry')
        vm.qmp('stop')
        text = vm.serial.read_text(errors='replace')
        assert 'BOOT: xhci_setup begin' not in text, 'detach raced native probing'
        vm.qmp('device_del', {'id': 'portable-usb'})
        assert 'portable-usb' not in vm.monitor('info usb')
        report['detached_before_native_probe'] = True
        vm.qmp('cont')
        marker = ('ROOT: STOP - bound root rejected error=-2' if baseline else
                  'xhci: waiting for bound root disk before partition scan')
        wait_raw(vm, lambda text: marker in text, 'native USB bootstrap observation')
        vm.qmp('stop')
        if not absent:
            # QEMU's legacy -drive backend is auto-deleted with usb-storage.
            # Reopen the same private disk before recreating the USB device.
            nodes = vm.qmp('query-named-block-nodes')
            if not any(node.get('node-name') == 'portable' for node in nodes):
                vm.qmp('blockdev-add', {'driver': 'raw', 'node-name': 'portable',
                                      'file': {'driver': 'file', 'filename': str(disk)}})
            vm.qmp('device_add', {'driver': 'usb-storage', 'id': 'portable-usb',
                                  'bus': 'bootusb.0', 'drive': 'portable'})
            report['reattached_after_initial_discovery'] = True
        vm.qmp('cont')
        if baseline or absent:
            wait_raw(vm, lambda text: 'ROOT: STOP - bound root rejected error=-2' in text,
                     'strict missing disk rejection')
            time.sleep(2)
            text = vm.serial.read_text(errors='replace')
            assert 'Mount bound FAT32 root OK' not in text and 'Creating User Process.' not in text
            if absent:
                assert 'bound disk not seen after USB rescans' in text
                assert 'disk absent; USB' in text
            vm.screenshot('missing-bound-disk')
            report['halted_before_login'] = True
        else:
            vm.wait_login()
            text = vm.log()
            assert 'bound disk found after USB rescan' in text
            assert 'VM hint: generic/VMware/real hardware' in text
            vm.desktop(first=True)
            report.update(ordinary_desktop=True, file_manager=True, product_content_painted=True)
        report['status'] = 'PASS'
    except BaseException as error:
        report.update(status='FAIL', error=repr(error))
        raise
    finally:
        vm.close()
        report['source_unchanged'] = digest(image) == original
        report['internal_disk_unchanged'] = digest(internal) == internal_hash
        (work / 'result.json').write_text(json.dumps(report, indent=2) + '\n')
    assert report['source_unchanged'] and report['internal_disk_unchanged']
    if not baseline and not absent:
        _, (system, _) = gpt(image)
        volume = str(disk) + '@@' + str(system['first'] * 512)
        current = subprocess.check_output(['mtype', '-i', volume, '::/var/log/xj380/serial-current.log'])
        assert b'bound disk found after USB rescan' in current and b'gpu desktop:' in current
        (work / 'serial-current.log').write_bytes(current)
        report['current_sha256'] = hashlib.sha256(current).hexdigest()
        (work / 'result.json').write_text(json.dumps(report, indent=2) + '\n')
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', required=True, type=Path)
    parser.add_argument('--binaries', required=True, type=Path)
    parser.add_argument('--artifact-dir', required=True, type=Path)
    parser.add_argument('--baseline', action='store_true', help='Expect the older product kernel to halt')
    parser.add_argument('--never-reattach', action='store_true', help='Verify bounded absence and visible rejection')
    args = parser.parse_args()
    require_unlocked(ROOT)
    work = args.artifact_dir.resolve()
    assert work.is_relative_to(Path('/var/tmp')) and not work.exists()
    run_case(args.image.resolve(), args.binaries.resolve(), work, args.baseline, args.never_reattach)
    print('PASS late USB bootstrap regression:', work, flush=True)


if __name__ == '__main__':
    main()
