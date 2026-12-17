"""Compare native XAPI resident paints on an owned Workstation CPU/GPU desktop.

The authenticated input is a bound GPT/ext4 disk with a FAT ESP and the test
account g2duser/framepass123. Both disposable clones receive the same frozen
build and ordinary resident probe. Output pixels come from the authenticated
loopback RFB console; no protocol probe or guest-memory pixels are accepted.
"""
import argparse
import json
from pathlib import Path
import re
import shutil

from run_graphics2d_qemu import copy_image, digest, make_png
from run_graphics_desktop_vmware import DesktopConsole
from run_native_ext4_qemu import ROOT
from run_paint_gpu_qemu import exercise_resident, prepare
from tools.build_guard import require_unlocked
from vmware_desktop_host import run_desktop


class ResidentConsole:
    """Use the pixel-located, stationary client origin for the common checks."""
    def __init__(self, console, origin):
        self.console, self.work, self.origin = console, console.work, tuple(origin)

    def serial(self):
        return self.console.serial()

    def key(self, value):
        self.console.key(ord(value))

    def wait(self, predicate, seconds, label):
        self.console.wait(lambda serial: predicate(), seconds, label)

    def probe_window(self):
        return {'geometry': {'bx': self.origin[0] - 12, 'by': self.origin[1] - 27}}

    def screenshot(self, name):
        self.console.capture(name)
        return self.work / (name + '.ppm')


def batches(serial):
    names = ('commands', 'seed', 'fills', 'blits', 'composites', 'device_commands', 'cpu_commands', 'patch')
    return [dict(zip(names, map(int, row))) for row in re.findall(
        r'gpu paint: resident commands=(\d+) seed=(\d+) fills=(\d+) blits=(\d+) composites=(\d+) '
        r'device_commands=(\d+) cpu_commands=(\d+) patch=(\d+)', serial)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--binaries', type=Path, default=ROOT / 'out')
    parser.add_argument('--probe', type=Path, required=True, help='matched paint_gpu_resident_probe.cpp user ELF')
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--vmrun', type=Path,
                        default=Path('/mnt/c/Program Files (x86)/VMware/VMware Workstation/vmrun.exe'))
    parser.add_argument('--keep-images', action='store_true')
    args = parser.parse_args()
    require_unlocked(ROOT)
    work = args.artifact_dir.resolve()
    work.mkdir(mode=0o700)
    source_hash = digest(args.image)
    result = {'status': 'RUNNING', 'source_image_sha256': source_hash, 'cases': {},
              'probe_sha256': digest(args.probe), 'observation': 'authenticated loopback Workstation RFB'}
    binaries = work / 'binaries'
    binaries.mkdir()
    for path in args.binaries.iterdir():
        if path.is_file() and (path.suffix in ('.elf', '.sys') or path.name in ('kernel.krl', 'BOOTX64.efi') or
                               '.so' in path.name):
            shutil.copy2(path, binaries / path.name)
    result['binaries'] = {path.name: digest(path) for path in binaries.iterdir()}
    probe = work / 'probe.elf'
    shutil.copy2(args.probe, probe)
    assert digest(probe) == result['probe_sha256']
    make_png(work / 'alpha.png')
    try:
        for mode in ('cpu', 'auto'):
            folder = work / mode
            folder.mkdir()
            disk = folder / 'system.img'
            copy_image(args.image, disk)
            fixture = prepare(disk, binaries, probe, work, mode)

            def exercise(observer, endpoint, serial_path):
                console = DesktopConsole(observer, endpoint, serial_path, folder)
                try:
                    report = console.exercise(mode)
                    adapter = ResidentConsole(console, report['resized']['client_origin'])
                    report['resident_paint'] = exercise_resident(adapter)
                    serial = console.serial()
                    resident = batches(serial)
                    if mode == 'auto':
                        assert {row['seed'] for row in resident} == {0, 1}, resident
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
                        assert 'CPU display recovery' not in serial
                    else:
                        assert not resident, resident
                    report.update({'resident_batches': resident, 'fixture': fixture})
                    return report
                except Exception:
                    console.capture('failure')
                    raise
                finally:
                    console.close()

            result['cases'][mode] = run_desktop(folder, disk, args.vmrun, exercise)
            host_log = (folder / 'vmware.log').read_text(errors='replace')
            renderer = re.findall(r'.*(?:DX\d+Renderer|VulkanRenderer|NVIDIA|llvmpipe|software renderer).*', host_log)
            result['cases'][mode]['host_renderer_log'] = renderer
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
        result['source_image_unchanged'] = digest(args.image) == source_hash
        result['probe_unchanged'] = digest(args.probe) == result['probe_sha256']
        result['build_inputs_unchanged'] = all(digest(args.binaries / name) == value
                                               for name, value in result['binaries'].items())
        (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    assert result['source_image_unchanged'] and result['probe_unchanged'] and result['build_inputs_unchanged']
    if not args.keep_images:
        # run_desktop returns only after retiring its exact owned VMX. Its
        # cleanup raises if Workstation still lists that guest after stop fails.
        for mode in ('cpu', 'auto'):
            for name in ('system.img', 'system.vmdk'):
                (work / mode / name).unlink()
    print('PASS native Workstation paint: retained mixed batches, exact CPU/GPU frames and readback:', work)


if __name__ == '__main__':
    main()
