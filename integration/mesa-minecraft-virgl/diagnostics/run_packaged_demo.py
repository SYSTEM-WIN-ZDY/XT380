#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Boot the disposable production Minecraft Demo image from the owned case."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import uuid

from packaged_demo import audit, debugfs, entries, require, unseeded_demo_entry

MODULE_SHA256 = '078b3dbbbb0c49943b1e5ab90f96065bdb54d3fe115b5cdf4f38d9ca233f2c89'
KERNEL = '/system/kernel.krl'
EFI = '/EFI/BOOT/BOOTX64.EFI'


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def record(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n')


def read(path):
    return json.loads(path.read_text())


def validate_disk(disk, evidence, work, kernel_sha256=None, *, absent=()):
    from run_busyterm_qemu import partition
    from tools.make_usb_image import gpt, images

    expected = read(evidence)['disk_readback']
    if kernel_sha256 is not None:
        expected[KERNEL] = kernel_sha256
    identity = digest(disk)
    with tempfile.TemporaryDirectory(prefix='packaged-preflight-', dir=work) as temporary:
        root = Path(temporary) / 'root.img'
        partition(disk, root)
        fsck = subprocess.run(['e2fsck', '-fn', root], capture_output=True, text=True)
        (work / 'prepared-fsck.log').write_text(fsck.stdout + fsck.stderr)
        require(fsck.returncode == 0, 'Preboot read-only ext4 check failed')
        entry = unseeded_demo_entry(root)
        for name in absent:
            path = Path(name)
            require(path.name not in entries(root, str(path.parent)), f'Image contains a test payload at {path}')
        disk_guid, parts = gpt(disk)
        esp, = [part for part in parts if part['type'] == images.ESP_TYPE_GUID]
        system, = [part for part in parts if part['number'] == 1]

        def esp_read(path):
            return subprocess.check_output(['mtype', '-i', f"{disk}@@{esp['first'] * 512}", '::' + path])

        bindings = esp_read('/' + images.ROOT_BINDING_PATH)
        binding = images.parse_root_binding(bindings)
        with root.open('rb') as stream:
            stream.seek(1024 + 0x68)  # ext4 s_uuid
            fs_uuid = uuid.UUID(bytes=stream.read(16))
        require(binding['filesystem'] == 'ext4' and
                (binding['disk_guid'], binding['root_guid'], binding['esp_guid'], binding['filesystem_uuid']) ==
                (disk_guid, system['guid'], esp['guid'], fs_uuid), 'EFI descriptor binds a different system partition')
        kernel = debugfs(root, 'cat ' + KERNEL).stdout
        require(kernel and esp_read(KERNEL) == kernel and
                (binding['kernel_size'], binding['kernel_crc32c']) == (len(kernel), images.crc32c(kernel)),
                'EFI and ext4 do not contain the same bound kernel')
        actual = {}
        for path, sha in expected.items():
            contents = esp_read(path) if path == EFI else kernel if path == KERNEL else debugfs(root, 'cat ' + path).stdout
            actual[path] = hashlib.sha256(contents).hexdigest()
            require(actual[path] == sha, f'Packaged image differs from the split GPU candidate at {path}')
    require(digest(disk) == identity, 'Image changed during read-only preflight')
    record(work / 'identity.json', actual)
    return {'scope': 'fresh-packaged-demo', 'demo': True, **entry, 'unseeded': True,
            'image': str(disk), 'image_sha256': identity, 'boot_binding_sha256': hashlib.sha256(bindings).hexdigest(),
            'kernel_override': kernel_sha256}


def proc_fields(proc):
    return (proc / 'stat').read_text().rsplit(')', 1)[1].split()


def uses_disk(arguments, disk):
    drive = b'if=none,id=system,format=raw,file=' + os.fsencode(disk) + b','
    return any(argument.startswith(drive) for argument in arguments.split(b'\0'))


def verify_vm(observer, work, disk, module):
    end = time.monotonic() + 70
    while observer.poll() is None and time.monotonic() < end:
        try:
            vm = read(work / 'qemu-pid.json')
            proc = Path('/proc', str(vm['pid']))
            fields = proc_fields(proc)
            require(vm['disk'] == str(disk) and int(fields[1]) == observer.pid and
                    uses_disk((proc / 'cmdline').read_bytes(), disk), 'QEMU does not belong to this trial')
            if any(line.endswith(str(module)) for line in (proc / 'maps').read_text().splitlines()):
                vm.update(start_ticks=int(fields[19]), module=str(module), module_sha256=MODULE_SHA256)
                record(work / 'live-verified.json', vm)
                return
        except (FileNotFoundError, ProcessLookupError, json.JSONDecodeError):
            pass
        time.sleep(.25)
    raise RuntimeError('No owned QEMU with the pinned VirGL module; see controlled-observer.log')


def ensure_idle_disk(disk):
    for proc in Path('/proc').glob('[0-9]*'):
        try:
            if uses_disk((proc / 'cmdline').read_bytes(), disk):
                raise RuntimeError(f'The disposable disk is still open in process {proc.name}')
        except (FileNotFoundError, ProcessLookupError):
            continue
        except PermissionError:
            if proc.stat().st_uid == os.getuid():
                raise RuntimeError('Cannot rule out an open disk in a same-user process') from None


def owned_file(path):
    return (path.resolve(strict=True) == path and path.is_file() and
            path.stat().st_uid == os.getuid() and path.stat().st_nlink == 1)


def extract_directory(case, work):
    directory = Path(read(work / 'extraction-location.json')['directory'])
    require(directory.parent == case / 'extracted' and
            re.fullmatch(r'minecraft-extracted-[a-z0-9_]+', directory.name) and
            directory.resolve(strict=True) == directory and directory.stat().st_uid == os.getuid(),
            'Extraction directory is not owned by this case')
    return directory


def cleanup(case, work, disk, passed, unlocked):
    unlocked()
    ensure_idle_disk(disk)
    paths = [disk, work / 'game.wav']
    directory = None
    if (work / 'extraction-location.json').is_file():
        directory = extract_directory(case, work)
        paths.append(directory / 'root-partition.img')
    # Keep a last frame on failure so a changed UI can be diagnosed.
    paths += [p for p in work.glob('*.png') if passed or p.name != 'controller-last-frame.png']
    paths = [path for path in paths if os.path.lexists(path)]
    require(all(owned_file(path) for path in paths), 'Refusing to remove an unowned trial file')
    reclaimed = sum(path.stat().st_blocks * 512 for path in paths)
    for path in paths:
        path.unlink()
    if directory is not None and not any(directory.iterdir()):
        directory.rmdir()
    if (work / 'control-location.json').is_file():
        control = Path(read(work / 'control-location.json')['directory'])
        if (control.parent == Path('/tmp') and re.fullmatch(r'xj380-minecraft-control-[a-z0-9_]+', control.name)
                and control.is_dir() and not control.is_symlink() and control.stat().st_uid == os.getuid()
                and not any(control.iterdir())):
            control.rmdir()
    record(work / 'owned-disk-cleanup.json', {'bytes_reclaimed': reclaimed})
    archive = case / f"packaged-demo-{'verified' if passed else 'incomplete'}-{time.time_ns()}"
    work.rename(archive)
    print(f'Evidence: {archive}; reclaimed {reclaimed / 1024**3:.2f} GiB', flush=True)


def run(case, work, disk, source, evidence, kernel_sha256, admission, unlocked):
    module = case / 'qemu-modules/hw-display-virtio-gpu-gl.so'
    require(digest(module) == MODULE_SHA256, 'Unexpected host VirGL module')
    env = {key: value for key, value in os.environ.items()
           if not key.startswith('XJ380_') and key not in ('LD_PRELOAD', 'SDL_VIDEO_X11_FORCE_EGL')}
    env.update(PYTHONDONTWRITEBYTECODE='1', XJ380_LOWER_TEST_WINDOW='1', QEMU_MODULE_DIR=str(module.parent),
               SDL_VIDEODRIVER='x11', SDL_VIDEO_X11_FORCE_EGL='0', GALLIUM_DRIVER='d3d12',
               MESA_LOADER_DRIVER_OVERRIDE='d3d12', MESA_D3D12_DEFAULT_ADAPTER_NAME='NVIDIA', LIBGL_ALWAYS_SOFTWARE='0')
    work.mkdir()
    (work / 'source').mkdir()
    observer = controller = None
    passed = False
    try:
        selected = validate_disk(disk, evidence, work, kernel_sha256)
        record(work / 'prepared.json', selected | {'project': str(source)})
        admission()

        def start(script, logfile):
            with (work / logfile).open('x') as log:
                return subprocess.Popen([sys.executable, str(case / script), work.name], cwd=case,
                                        env=env, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)

        observer = start('observe_ab.py', 'controlled-observer.log')
        verify_vm(observer, work, disk, module)
        controller = start('control_ab.py', 'detached-controller.log')
        print('Started fresh packaged Demo; waiting for first account and gameplay', flush=True)
        end = time.monotonic() + 2150
        while observer.poll() is None:
            if controller.poll() not in (None, 0):
                # Let the observer retire QEMU and read the private disk before
                # cleanup. SIGTERM skips the observer's post-run extraction.
                (work / 'collect-after-controller-error').touch(exist_ok=False)
                try:
                    observer.wait(timeout=45)
                except subprocess.TimeoutExpired:
                    pass
                raise RuntimeError('Controller failed; see detached-controller.log and stopped guest logs')
            require(time.monotonic() < end, 'Packaged Demo did not finish in time')
            time.sleep(1)
        require(observer.returncode == 0 and controller.wait(timeout=15) == 0,
                'Observer or controller did not finish successfully')
        partition = extract_directory(case, work) / 'root-partition.img'
        require(owned_file(partition), 'Stopped guest partition is not owned by this run')
        summary = audit(work, partition)
        record(work / 'packaged-demo-audit.json', summary)
        result = read(work / 'result.json')
        result.update(ordinary_desktop_acceptance=True, gameplay_acceptance=True)
        record(work / 'result.json', result)
        print(json.dumps(summary, indent=2), flush=True)
        passed = True
    finally:
        if controller is not None and controller.poll() is None:
            controller.terminate()
            try:
                controller.wait(timeout=10)
            except subprocess.TimeoutExpired:
                controller.kill()
                controller.wait(timeout=5)
        if observer is not None and observer.poll() is None:
            observer.terminate()
            observer.wait(timeout=60)
        cleanup(case, work, disk, passed, unlocked)


def interrupted(signum, _frame):
    raise KeyboardInterrupt(f'Received signal {signum}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--admit-only', action='store_true', help='check resources without opening a disk')
    mode.add_argument('--preflight', action='store_true', help='validate the packaged image without booting')
    parser.add_argument('--kernel-sha256', help='pin a replacement kernel for a single-variable packaged boot')
    args = parser.parse_args()
    if args.kernel_sha256 is not None and not re.fullmatch(r'[0-9a-f]{64}', args.kernel_sha256):
        parser.error('--kernel-sha256 must be a lowercase SHA-256 digest')
    case = Path.cwd().resolve()
    owner = read(case / 'owner.json')
    project, shared, source = (Path(owner[key]) for key in ('project', 'input_project', 'frozen_wayland'))
    require(case == Path(owner['case']) and case.parent == project / 'out' and
            owner['experiment'] == 'native Minecraft on XSK2.1 Mesa', 'Run this from the owned Minecraft case')
    work, disk = case / 'packaged', case / 'packaged-demo.img'
    sys.path[:0] = [str(case), str(source / 'tests'), str(source)]
    from qemu_host_guard import require_clear, snapshot

    def unlocked():
        for directory in (project, shared, shared / 'OpenXJ380', source):
            require(not os.path.lexists(directory / '.dontclean'), f'Build lock in {directory}')

    def admission():
        unlocked()
        state = snapshot(shared)
        record(case / 'perf/packaged-demo-host-latest.json', state)
        require_clear(state)
        require(os.access('/dev/kvm', os.R_OK | os.W_OK), 'KVM is not accessible')
        require(shutil.disk_usage(case).free >= 6 * 1024**3, 'Packaged Demo needs 6 GiB free in the private filesystem')

    evidence = Path(__file__).resolve().parents[1] / 'evidence/xsk21-minecraft-gpu-profile-20261205.json'
    signal.signal(signal.SIGTERM, interrupted)
    # Serialize with the fixed-scene runner, keeping both images and results separate.
    with (case / 'perf/vsync-run.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        unlocked()
        if args.admit_only:
            admission()
            print('Packaged Demo KVM admission passed')
            return
        require(not os.path.lexists(work) and owned_file(disk), 'Provide a disposable packaged-demo.img in the owned case')
        ensure_idle_disk(disk)
        if args.preflight:
            with tempfile.TemporaryDirectory(prefix='packaged-check-', dir=case) as temporary:
                print(json.dumps(validate_disk(disk, evidence, Path(temporary), args.kernel_sha256), indent=2))
            return
        admission()
        run(case, work, disk, source, evidence, args.kernel_sha256, admission, unlocked)


if __name__ == '__main__':
    try:
        main()
    except (KeyboardInterrupt, RuntimeError, OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(str(error) or 'Cancelled packaged Demo')
