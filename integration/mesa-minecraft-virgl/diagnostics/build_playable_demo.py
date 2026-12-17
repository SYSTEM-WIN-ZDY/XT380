#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build a playable Demo from an archived performance run or boot a packaged image."""

import argparse
import hashlib
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

from minecraft_frame_time import AGENT, launcher_with_frame_timing
from minecraft_vsync import LAUNCHER
from packaged_demo import require
from run_packaged_demo import digest, read, record, validate_disk

PROJECT = Path(__file__).resolve().parents[3]
OUT = PROJECT / 'out'
MODULE = 'qemu-modules/hw-display-virtio-gpu-gl.so'
DISK = 'packaged-demo.img'
QEMU_SHA256 = 'fa552a45c337a88fe71e1e1af9ebace875f30e88685a6986d9406c92efaf44cb'

sys.path[:0] = [str(PROJECT), str(PROJECT / 'tests')]
from tools.build_guard import require_unlocked
from tools.qemu_acceleration import cpu_arguments
from tools.qemu_sdl import display_environment, display_options


def demo_launcher(original, options, window):
    marker = b'exec /usr/bin/java17 '
    require(original.count(marker) == 1, 'Unexpected Minecraft launcher')
    width, height = map(int, window)
    values = ' '.join(shlex.quote(f'{key}:{value}') for key, value in options.items())
    profile = f'''if [ "$#" -eq 1 ] && [ "$1" = --demo ]; then
    game_dir="$HOME/.local/share/minecraft/1.20.4"
    if [ ! -e "$game_dir/options.txt" ]; then
        mkdir -p "$game_dir"
        (umask 077; set -C; printf '%s\\n' {values} > "$game_dir/options.txt") || [ -f "$game_dir/options.txt" ]
    fi
    set -- "$@" --width {width} --height {height}
fi

'''
    return original.replace(marker, profile.encode() + marker)


def build(run):
    replay = run.parent
    require(replay.parent == OUT and run.name.startswith('packaged-demo-verified-'),
            'Select an archived packaged Demo run from this worktree')
    owner = read(replay / 'owner.json')
    require(Path(owner['case']) == replay and Path(owner['project']) == PROJECT,
            'Unexpected replay ownership')
    source_tree, cache_root = replay / 'tree', Path(owner['input_project'])
    for directory in (PROJECT, PROJECT / 'OpenXJ380', source_tree, cache_root, cache_root / 'OpenXJ380'):
        require_unlocked(directory)

    profile = read(replay / 'profile-identity.json')
    require('fixed_world' not in profile, 'Select a run with a newly generated Demo world')
    expected = profile['disk_readback'].copy()
    require(read(run / 'identity.json') == expected and read(run / 'result.json')['gameplay_acceptance'],
            'The selected replay has no verified packaged payload')
    options, window = profile['performance_options'], profile['window_pixels']
    module_hash = profile['source']['trial_options']['host_module_sha256']
    require(digest(replay / MODULE) == module_hash == read(run / 'live-verified.json')['module_sha256'],
            'The VirGL module differs from the recorded module')

    case = Path(tempfile.mkdtemp(prefix='minecraft-playable.', dir=OUT))
    print(case, flush=True)
    tree, temporary = case / 'tree', case / 'tmp'
    temporary.mkdir()
    subprocess.run(['cp', '-a', '--reflink=auto', '--', source_tree, tree], check=True)
    shutil.copytree(replay / 'package-cache', case / 'package-cache', symlinks=True)
    (case / MODULE).parent.mkdir()
    shutil.copy2(replay / MODULE, case / MODULE)

    # Package through the normal runtime verifier so the installed manifest
    # covers the production launcher and payloads.
    launcher = tree / 'resources/minecraft-client17/minecraft-client17'
    stage = tree / 'stage_performance.py'
    require(all(path.is_file() and path.resolve() == path for path in (launcher, stage)),
            'Expected regular staging inputs in the private copy')
    if profile.get('performance_options_supplied_by_launcher'):
        instrumented = launcher_with_frame_timing(launcher.read_bytes())
        require(hashlib.sha256(instrumented).hexdigest() == expected[LAUNCHER],
                'The production launcher does not match the measured launcher')
    else:
        launcher.write_bytes(demo_launcher(launcher.read_bytes(), options, window))
    subprocess.run(['bash', '-n', launcher], check=True)
    expected[LAUNCHER] = digest(launcher)
    del expected[AGENT]
    stage.write_text(
        "from tools import ninja_build\nninja_build.vdisk(complete=False, filesystem='ext4')\n")
    env = {key: value for key, value in os.environ.items()
           if not key.startswith(('XJ380_', 'IMAGE_', 'VDISK_', 'XBPS_', 'MINECRAFT_'))}
    env.update(PYTHONDONTWRITEBYTECODE='1', TMPDIR=str(temporary), IMAGE_PACKAGE_MANAGER='none',
               IMAGE_MINECRAFT_CLIENT17='1', BF_DIR=str(case / 'package-cache'),
               JDK_CACHEDIR=str(cache_root / 'Bf/jdk-cache'), VDISK_IMAGE=str(case / DISK),
               VDISK_ROOT=str(case / 'package-root'))
    with (case / 'packaging.log').open('x') as log:
        subprocess.run(['./ninja', '-f', 'packaging.ninja', 'vdisk'], cwd=tree, env=env, check=True,
                       stdout=log, stderr=subprocess.STDOUT)

    record(case / 'payloads.json', {'disk_readback': expected})
    preflight = validate_disk(case / DISK, case / 'payloads.json', case, absent=(AGENT,))
    require(digest(case / MODULE) == module_hash, 'VirGL module changed during packaging')
    record(case / 'playable.json', preflight | {
        'performance_run': str(run.relative_to(PROJECT)), 'source': profile['source'],
        'options': options, 'window_pixels': window, 'module_sha256': module_hash,
    })
    print(f'Verified the fresh Demo image at {case / DISK}', flush=True)


def boot(case):
    require(case.parent == OUT, 'Select a packaged image directory under out/')
    require_unlocked(PROJECT)
    profile = read(case / 'playable.json')
    vcpus = profile.get('qemu_vcpus', 4)
    require(type(vcpus) is int and vcpus > 0, 'Invalid QEMU vCPU count in playable.json')
    firmware_sha256 = profile.get('firmware_sha256')
    firmware = 'OVMF.fd' if firmware_sha256 is not None else 'tree/OVMF.fd'
    require((case / firmware).is_file(), 'The playable OVMF firmware is missing')
    if firmware_sha256 is not None:
        require(digest(case / firmware) == firmware_sha256, 'The playable OVMF firmware changed')
    qemu = shutil.which('qemu-system-x86_64')
    require(qemu and digest(Path(qemu)) == QEMU_SHA256, 'This module requires the QEMU build used in the replay')
    require(digest(case / MODULE) == profile['module_sha256'], 'The playable VirGL module changed')
    qemu = str(Path(qemu).resolve(strict=True))
    require((case / DISK).is_file(), 'The playable image is missing')
    command = [qemu, '-name', 'XJ380 Minecraft', '-machine', 'q35', *cpu_arguments('kvm'),
               '-m', '6144', '-smp', str(vcpus), '-bios', firmware, '-display', display_options(),
               '-monitor', 'stdio', '-serial', f'file:serial-{time.time_ns()}.log', '-no-reboot', '-nic', 'none',
               '-drive', f'if=none,id=system,format=raw,file={DISK},cache=writeback',
               '-device', 'ahci,id=ahci', '-device', 'ide-hd,bus=ahci.0,drive=system,bootindex=0',
               '-vga', 'none', '-device', 'virtio-vga-gl', '-device', 'virtio-rng-pci',
               '-audiodev', 'pa,id=snd0', '-device', 'ich9-intel-hda',
               '-device', 'hda-output,use-timer=off,audiodev=snd0']
    env = display_environment()
    env.pop('LD_PRELOAD', None)
    env.update(QEMU_MODULE_DIR=str((case / MODULE).parent),
               SDL_VIDEO_X11_FORCE_EGL='0', GALLIUM_DRIVER='d3d12', MESA_LOADER_DRIVER_OVERRIDE='d3d12',
               MESA_D3D12_DEFAULT_ADAPTER_NAME='NVIDIA', LIBGL_ALWAYS_SOFTWARE='0')
    os.chdir(case)
    os.execve(qemu, command, env)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('build').add_argument('archive', type=Path)
    commands.add_parser('boot').add_argument('image_directory', type=Path)
    args = parser.parse_args()
    if args.command == 'build':
        build(args.archive.resolve(strict=True))
    else:
        boot(args.image_directory.resolve(strict=True))


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
