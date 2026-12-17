#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run the pinned Minecraft comparison or a separate Wayland diagnostic."""
from pathlib import Path
import fcntl
import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time

case = Path.cwd().resolve()
owner = json.loads((case / 'owner.json').read_text())
project, shared, frozen = (Path(owner[key]).resolve() for key in ('project', 'input_project', 'frozen_wayland'))
if not case.is_relative_to(project / 'out'):
    sys.exit('Run this diagnostic from its owned private case under the active Mesa worktree')
assert case == Path(owner['case']) and case.parent == project / 'out'
assert 'game.img' in owner['owned_paths']
home = project / 'integration/mesa-minecraft-virgl'
sys.path[:0] = [str(home / 'diagnostics'), str(frozen / 'tests')]
from attribute_wayland_frames import summarize as summarize_frames
from minecraft_frame_time import AGENT, launcher_with_frame_timing, summarize as summarize_frame_time
from minecraft_vsync import (LAUNCHER, OPTIONS, compare, native_launcher, normalized_command, options_for,
                             summarize, wait_for_idle_host)
from qemu_host_guard import require_clear, snapshot
from sheet_fence_trial import GRAPHICS, PROBE_ENV, module_for
from wayland_frame_trial import EGL_VENDOR, LIBRARY, WAYLAND, launcher_with_trace, validate_payloads

reference = Path(os.environ['XJ380_VSYNC_REFERENCE']).resolve(strict=True)
sealed = (reference / 'audio-options.txt').read_bytes()
baseline = case / 'perf-used-ring-verified'
work, disk = case / 'candidate', case / 'game.img'
module_dir = case / 'qemu-modules'
module = module_dir / 'hw-display-virtio-gpu-gl.so'
module_hash = '3eb2246603bdf2937ae0c7b39f2db68f82812280cfd964895d0340f7dd6a0fc1'
assert hashlib.sha256(module.read_bytes()).hexdigest() == module_hash
parallel_test_memory_mib = os.environ.get('XJ380_TEST_MEMORY_MIB', '4096')
runner_env = {key: value for key, value in os.environ.items()
              if not key.startswith('XJ380_') and key not in ('LD_PRELOAD', 'SDL_VIDEO_X11_FORCE_EGL')}
runner_env.update(PYTHONDONTWRITEBYTECODE='1', XJ380_LOWER_TEST_WINDOW='1',
                  QEMU_MODULE_DIR=str(module_dir), SDL_VIDEODRIVER='x11', SDL_VIDEO_X11_FORCE_EGL='0',
                  GALLIUM_DRIVER='d3d12', MESA_LOADER_DRIVER_OVERRIDE='d3d12',
                  MESA_D3D12_DEFAULT_ADAPTER_NAME='NVIDIA', LIBGL_ALWAYS_SOFTWARE='0')
if os.environ.get('XJ380_ALLOW_HOST_CONTENTION') == '1':
    runner_env.update(XJ380_ALLOW_HOST_CONTENTION='1',
                      XJ380_TEST_MEMORY_MIB=parallel_test_memory_mib)


def read(path, name):
    return json.loads((path / name).read_text())


def write(path, name, value):
    (path / name).write_text(json.dumps(value, indent=2) + '\n')


def unlocked():
    for repo in (project, shared, shared / 'OpenXJ380', frozen, case / 'stage-base'):
        if os.path.lexists(repo / '.dontclean'):
            raise RuntimeError(f'Build lock present: {repo}')


def admission(*, wait=False):
    unlocked()
    if not os.access('/dev/kvm', os.R_OK | os.W_OK):
        raise RuntimeError('KVM is not accessible')
    if shutil.disk_usage(case).free < 6 * 1024**3:
        raise RuntimeError('The private test filesystem needs 6 GiB of free space')
    allow_host_contention = os.environ.get('XJ380_ALLOW_HOST_CONTENTION') == '1'

    def record_host():
        unlocked()
        state = snapshot(shared)
        write(case / 'perf', 'vsync-host-latest.json', state)
        return state

    def require_parallel_capacity(state):
        required_memory_kib = (int(parallel_test_memory_mib) + 1024) * 1024
        if (state['root_lock_present'] or state['windows_vms'] or state['active_peer_test_jobs'] or
                state['build_or_archive_jobs'] or state['available_memory_kib'] < required_memory_kib):
            raise RuntimeError(
                f'Parallel test needs {parallel_test_memory_mib} MiB guest memory plus 1024 MiB host headroom: ' +
                json.dumps(state))

    if wait:
        if allow_host_contention:
            require_parallel_capacity(record_host())
        else:
            wait_for_idle_host(record_host, require_clear)
    else:
        state = record_host()
        if allow_host_contention:
            require_parallel_capacity(state)
        else:
            require_clear(state)


def proc_fields(pid):
    return Path('/proc', str(pid), 'stat').read_text().rsplit(')', 1)[1].split()


def verify_vm(observer, host_module, host_module_hash):
    # The observer takes two host samples and can wait at each one.
    until = time.monotonic() + 165
    while observer.poll() is None and time.monotonic() < until:
        try:
            vm = read(work, 'qemu-pid.json')
            proc = Path('/proc', str(vm['pid']))
            assert vm['disk'] == str(disk) and os.fsencode(disk) in (proc / 'cmdline').read_bytes()
            fields = proc_fields(vm['pid'])
            assert int(fields[1]) == observer.pid, 'QEMU is not a child of this observer'
            if any(row.endswith(str(host_module)) for row in (proc / 'maps').read_text().splitlines()):
                vm.update(start_ticks=int(fields[19]), module=str(host_module), module_sha256=host_module_hash)
                write(work, 'live-verified.json', vm)
                return vm
        except (FileNotFoundError, ProcessLookupError, json.JSONDecodeError):
            pass
        time.sleep(.25)
    raise RuntimeError('Observer did not start an owned QEMU with the pinned VirGL module')


def distribution_virgl():
    path = Path('/usr/lib/x86_64-linux-gnu/qemu/hw-display-virtio-gpu-gl.so').resolve(strict=True)
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if digest == module_hash:
        raise RuntimeError('Worker placement requires the distribution VirGL module')
    return path, digest


def teardown(label, observer):
    # The observer waits for QEMU and only then audits/extracts the disk.
    # Do not unlink an image if process ownership or retirement is unresolved.
    if observer is not None and observer.poll() is None:
        raise RuntimeError('Cannot clean up a live observer')
    assert work.is_dir() and work.resolve(strict=True) == work and work.stat().st_uid == os.getuid()
    label_dir = case / label
    assert not os.path.lexists(label_dir)
    pid_record = work / 'qemu-pid.json'
    if pid_record.exists():
        pid = read(work, 'qemu-pid.json')['pid']
        pid_path = Path('/proc', str(pid))
        try:
            if (proc_fields(pid)[0] != 'Z' and os.fsencode(disk) in (pid_path / 'cmdline').read_bytes()):
                raise RuntimeError('Cannot clean up a live QEMU disk')
        except (FileNotFoundError, ProcessLookupError):
            pass
    for proc in Path('/proc').glob('[0-9]*'):
        try:
            args = (proc / 'cmdline').read_bytes().split(b'\0')
            if args and Path(os.fsdecode(args[0])).name.startswith('qemu-system') and any(
                    argument.startswith(b'if=none,id=system,') and b'file=' + os.fsencode(disk) + b',' in argument
                    for argument in args[1:]):
                raise RuntimeError(f'Owned disk is still open in QEMU {proc.name}')
        except (FileNotFoundError, PermissionError, ProcessLookupError):
            pass

    unlocked()
    files = [disk, case / 'staging-root.ext4', work / 'game.wav']
    if (work / 'extraction-location.json').exists():
        ext = Path(read(work, 'extraction-location.json')['directory'])
        assert ext.parent == case / 'extracted' and ext.resolve(strict=True) == ext
        assert re.fullmatch(r'minecraft-extracted-[a-z0-9_]+', ext.name)
        assert set(ext.iterdir()) <= {ext / 'root-partition.img'}
        files.append(ext / 'root-partition.img')
    else:
        ext = None
    files += list(work.glob('*.png'))
    for rejected in work.glob('rejected-vsync-sample-*'):
        assert rejected.is_dir() and rejected.resolve(strict=True) == rejected
        files += list(rejected.glob('*.png'))
    directories = [case / 'Demo_World', case / 'donor-world']
    for directory in directories:
        if directory.exists():
            assert directory.is_dir() and directory.resolve(strict=True) == directory
            assert all(not p.is_symlink() for p in directory.rglob('*'))
    files = [f for f in files if os.path.lexists(f)]
    assert all(f.is_file() and f.resolve(strict=True) == f and f.stat().st_uid == os.getuid() and
               f.stat().st_nlink == 1 for f in files)
    released = sum(f.stat().st_blocks * 512 for f in files)
    for directory in directories:
        if directory.exists():
            released += sum(f.stat().st_blocks * 512 for f in directory.rglob('*') if f.is_file())
            shutil.rmtree(directory)
    for f in files:
        f.unlink()
    if ext:
        ext.rmdir()
    if (work / 'control-location.json').exists():
        control = Path(read(work, 'control-location.json')['directory'])
        assert control.parent == Path('/tmp') and re.fullmatch(r'xj380-minecraft-control-[a-z0-9_]+', control.name)
        if control.is_dir() and not control.is_symlink() and control.stat().st_uid == os.getuid() and not any(control.iterdir()):
            control.rmdir()
    write(work, 'owned-disk-cleanup.json', {'bytes_reclaimed': released, 'qemu_started': pid_record.exists()})
    work.rename(label_dir)
    print(f'Archived {label}; reclaimed {released / 1024**3:.2f} GiB', flush=True)


def run_arm(enabled, frame_payloads=None, sheet_fences=False, egl=None, *, placement=None, frame_agent=None):
    name = 'on' if enabled else 'off'
    trial = f'vsync-{name}'
    sync_timing = validate_payloads(*frame_payloads, egl) if frame_payloads else False
    if sheet_fences:
        trial = 'sheet-fences'
    elif frame_payloads:
        probe = 'mesa-client' if egl else ('wayland-sync' if sync_timing else 'wayland-frames')
        trial = f'{probe}-vsync-{name}'
    elif placement:
        trial = f'placement-{placement}-vsync-{name}'
    success = f'{trial}-verified'
    assert not any(os.path.lexists(p) for p in (work, disk, case / success, case / 'staging-root.ext4',
                                                case / 'Demo_World', case / 'donor-world'))
    admission(wait=True)
    observer = controller = None
    label = f'{trial}-incomplete-{time.time_ns()}'
    try:
        env = runner_env | {'XJ380_VIRGL_REPLY_POLLING': 'used-ring'}
        host_module, host_module_hash = module, module_hash
        expected = read(baseline, 'identity.json')
        expected_inputs = read(baseline, 'inputs.json')
        assert len(expected) == 94
        launcher = native_launcher(reference, expected[LAUNCHER])
        options = sealed if sheet_fences else options_for(sealed, enabled)
        if not sheet_fences:
            env['XJ380_MINECRAFT_VSYNC'] = name
            expected[OPTIONS] = hashlib.sha256(options).hexdigest()
        if placement:
            host_module, host_module_hash = distribution_virgl()
            env.pop('QEMU_MODULE_DIR')
            env.update(XJ380_GFX_WORKER_PLACEMENT=placement, XJ380_GUEST_CPU_PROFILE='1',
                       XJ380_MINECRAFT_FRAME_AGENT=str(frame_agent))
            pins = read(case / 'perf/worker-placement-untraced', 'kernels.json')
            expected.update({'/system/kernel.krl': pins['kernel_sha256'][placement],
                             LAUNCHER: hashlib.sha256(launcher_with_frame_timing(launcher)).hexdigest(),
                             AGENT: hashlib.sha256(frame_agent.read_bytes()).hexdigest()})
        if sheet_fences:
            _, pin = module_for(case)
            env.update({PROBE_ENV: '1', 'XJ380_MINECRAFT_SCANOUT_TRACE': '1'})
            expected[GRAPHICS] = pin['sha256']
        elif frame_payloads:
            wayland, library = frame_payloads
            env.update(XJ380_WAYLAND_FRAME_ELF=str(wayland), XJ380_WAYLAND_FRAME_LIBRARY=str(library),
                       XJ380_MINECRAFT_SCANOUT_TRACE='1')
            expected.update({WAYLAND: hashlib.sha256(wayland.read_bytes()).hexdigest(),
                             LIBRARY: hashlib.sha256(library.read_bytes()).hexdigest(),
                             LAUNCHER: hashlib.sha256(launcher_with_trace(launcher, client_timing=bool(egl))).hexdigest()})
            if egl:
                if enabled:
                    raise RuntimeError('Client callback attribution requires VSync disabled')
                env['XJ380_MESA_CLIENT_EGL'] = str(egl)
                expected[EGL_VENDOR] = hashlib.sha256(egl.read_bytes()).hexdigest()
        print(f'Staging {trial} after admission', flush=True)
        subprocess.run([sys.executable, str(case / 'stage_game.py'), str(case), str(shared), str(project),
                        str(reference), str(frozen)], env=env, check=True, cwd=case)
        assert expected == read(work, 'identity.json')
        inputs = read(work, 'inputs.json')
        if placement:
            boot = inputs.pop('boot')
            old_boot = expected_inputs.pop('boot')
            assert boot['binding_sha256'] != old_boot['binding_sha256']
        assert inputs == expected_inputs
        prepared = read(work, 'prepared.json')
        assert prepared.get('wayland_frame_timing', False) == bool(frame_payloads)
        assert prepared.get('wayland_sync_timing', False) is sync_timing
        assert prepared.get('mesa_client_timing', False) is bool(egl)
        assert prepared.get('sheet_fence_observation', False) == sheet_fences
        assert prepared.get('guest_vsync') is (None if sheet_fences else enabled)
        assert prepared.get('graphics_worker_placement') == placement
        assert ('frame_time_clock_anchor' in prepared) == bool(placement)
        admission(wait=True)
        with (work / 'controlled-observer.log').open('x') as log:
            observer = subprocess.Popen([sys.executable, str(case / 'observe_ab.py'), 'candidate'], cwd=case,
                                        env=env, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        print(f'Started observer for {trial}:', observer.pid, flush=True)
        verify_vm(observer, host_module, host_module_hash)
        with (work / 'detached-controller.log').open('x') as log:
            controller = subprocess.Popen([sys.executable, str(case / 'control_ab.py'), 'candidate'],
                                          cwd=case, env=env, stdin=subprocess.DEVNULL,
                                          stdout=log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 2200
        while observer.poll() is None:
            if controller.poll() not in (None, 0):
                raise RuntimeError(f'Controller exit {controller.returncode}; see detached-controller.log')
            if time.monotonic() >= deadline:
                raise RuntimeError('Observer did not finish within the trial deadline')
            time.sleep(1)
        code, controller_code = observer.returncode, controller.wait(timeout=15)
        if code or controller_code:
            raise RuntimeError(f'Observer/controller exit {code}/{controller_code}')
        assert read(work, 'host-gl.json') == read(baseline, 'host-gl.json')
        click = shared / ('out/minecraft/qemu-tcg-20261201/inputs/usr/share/minecraft-client/1.20.4/'
                          'assets/objects/ec/ec4f4d122ab7c5d44e48419de0e3de1b0922514d')
        audio = subprocess.run([sys.executable, str(home/'audio/check_capture.py'), str(work/'game.wav'), str(click)],
                               capture_output=True, text=True, env=env)
        if audio.returncode not in (0, 1) or not audio.stdout:
            raise RuntimeError(audio.stderr or 'Audio verifier did not return a result')
        write(work, 'music-and-ui-sounds.json', json.loads(audio.stdout))
        audit = subprocess.run([sys.executable, str(case / 'audit_reply_polling.py')], cwd=case, env=env,
                               capture_output=True, text=True)
        (work / 'gameplay-audit.log').write_text(audit.stdout + audit.stderr)
        audit.check_returncode()
        if sheet_fences:
            from attribute_minecraft_scanout import summarize_sample
            assert (work / 'desktop-game-options.txt').read_bytes() == sealed
            summary = summarize_sample(work)
            audit_name = 'sheet-fence-audit.json'
        elif frame_payloads:
            if (work / 'desktop-game-options.txt').read_bytes() != options:
                raise RuntimeError('Stopped guest options do not match the selected Wayland swap setting')
            if error := read(work, 'desktop-extracted.json').get('frame_timing_error'):
                raise RuntimeError(error)
            summary = summarize_frames(work)
            audit_name = 'wayland-frame-audit.json'
        else:
            summary = summarize(work, sealed, enabled)
            audit_name = 'vsync-audit.json'
        write(work, audit_name, summary)
        print(json.dumps(summary), flush=True)
        if sheet_fences:
            guest = summary['guest_output_timings'] or {}
            probe = guest.get('full_scene_sheet_frames', {}).get('device_fence_observation', {})
            if not probe.get('complete_frames'):
                raise RuntimeError('The scanout sample contains no complete sheet fence observations')
        elif not frame_payloads and not summary['eligible']:
            label = f'{trial}-ineligible-{time.time_ns()}'
            raise RuntimeError('Frame-rate window disqualified: ' + '; '.join(summary['reasons']))
        if placement:
            game = read(work, 'reply-polling-audit.json')
            if game.get('graphics_worker_placement') != placement or not game['audio']['passed']:
                raise RuntimeError('Worker placement or the captured UI sound was not verified')
            timing = summarize_frame_time(work, read(work, 'measurement.json'))
            write(work, 'minecraft-frame-time.json', timing)
            print(json.dumps(timing), flush=True)
        label = success
    finally:
        if controller is not None and controller.poll() is None:
            controller.terminate()
            try:
                controller.wait(timeout=5)
            except subprocess.TimeoutExpired:
                controller.kill()
                controller.wait(timeout=5)
        if observer is not None and observer.poll() is None:
            print('Stopping the owned observer so it can release the test disk', flush=True)
            observer.terminate()
            observer.wait(timeout=90)
        if work.is_dir():
            try:
                result = read(work, 'result.json')
            except (OSError, json.JSONDecodeError):
                result = {}
            audit_complete = (result.get('guest_poweroff') is True and
                              result.get('qemu_exit') == 0 and
                              result.get('readonly_fsck') == 0 and
                              result.get('forced') is False and
                              not result.get('runner_error'))
            if audit_complete:
                teardown(label, observer)
            else:
                print(f'Preserving incomplete trial image and evidence at {work}', flush=True)
    return case / success


def compare_placement(default, ap, frame_agent):
    old, new = (read(path, 'identity.json') for path in (default, ap))
    assert len(old) == 95 and old.keys() == new.keys()
    assert [name for name in old if old[name] != new[name]] == ['/system/kernel.krl']
    assert old[AGENT] == hashlib.sha256(frame_agent.read_bytes()).hexdigest()
    assert normalized_command(default) == normalized_command(ap)
    assert read(default, 'host-gl.json') == read(ap, 'host-gl.json')
    inputs_a, inputs_b = (read(path, 'inputs.json') for path in (default, ap))
    boot_a, boot_b = inputs_a.pop('boot'), inputs_b.pop('boot')
    assert inputs_a == inputs_b and boot_a['binding_sha256'] != boot_b['binding_sha256']
    a, b = (read(path, 'live-verified.json') for path in (default, ap))
    assert a['module_sha256'] == b['module_sha256'] != module_hash and a['module'] == b['module']
    control, candidate = (read(path, 'vsync-audit.json') for path in (default, ap))
    assert control['guest_shutdown_ns'] < candidate['before_spawn_ns']
    assert all(run['complete_scene_samples'] and len(run['samples']) == 20 for run in (control, candidate))
    build = read(case / 'perf/worker-placement-untraced', 'kernels.json')
    runs = {}
    for name, path, fps, identity in (('default', default, control, old), ('ap', ap, candidate, new)):
        gameplay = read(path, 'reply-polling-audit.json')
        assert gameplay['graphics_worker_placement'] == name
        assert identity['/system/kernel.krl'] == build['kernel_sha256'][name]
        result = read(path, 'result.json')
        runs[name] = {'fps': fps, 'frame_time': read(path, 'minecraft-frame-time.json'),
                      'graphics2d_vcpu': gameplay['graphics2d_vcpu'],
                      'frames': gameplay['game_frame_counts'], 'audio_passed': gameplay['audio']['passed'],
                      'qemu_memory_mib': result['memory_mib'],
                      'host_admission': read(path, 'host-admission.json')['before_qemu_spawn'],
                      'saved_player_position': gameplay['retained_player_position'],
                      'saved_player_rotation': gameplay['retained_player_rotation'],
                      'qemu_exit': gameplay['qemu_exit'], 'readonly_fsck': gameplay['readonly_fsck'],
                      'cleanup': read(path, 'owned-disk-cleanup.json')}
    assert runs['default']['graphics2d_vcpu'] != runs['ap']['graphics2d_vcpu']
    assert runs['default']['qemu_memory_mib'] == runs['ap']['qemu_memory_mib']
    performance_eligible = control['eligible'] and candidate['eligible']
    observed_median_fps_change = candidate['fps']['median'] - control['fps']['median']
    observed_frame_time_change = {
        key: runs['ap']['frame_time'][key] - runs['default']['frame_time'][key]
        for key in ('median_ms', 'p95_ms', 'p99_ms')
    }
    host_contended = any(
        any('Host activity' in reason for reason in summary['reasons'])
        for summary in (control, candidate)
    )
    return {'performance_eligible': performance_eligible, 'host_contended': host_contended,
            'observed_median_fps_change': observed_median_fps_change,
            'median_fps_change': observed_median_fps_change if performance_eligible else None,
            'observed_ap_minus_default_frame_time_ms': observed_frame_time_change,
            'ap_minus_default_frame_time_ms': observed_frame_time_change if performance_eligible else None,
            'host_gl': read(ap, 'host-gl.json'), 'host_module': b['module'],
            'host_module_sha256': b['module_sha256'],
            'scene': {'window': [854, 480], 'visible_chunks': 383, 'render_distance': 12, 'fps_limit': 120,
                      'vsync': False, 'sample_seconds': 60},
            'build': build,
            'identical_guest_payloads': len(old) - 1, 'frame_agent_sha256': old[AGENT],
            'runs': runs}


def interrupted(number, _frame):
    raise KeyboardInterrupt(f'Received signal {number}')


def main():
    args = sys.argv[1:]
    frame_modes = {'--wayland-frames': True, '--wayland-frames-off': False}
    single_arms = {'--vsync-on': True, '--vsync-off': False}
    single_modes = {'--admit-only', '--sheet-fences', *single_arms}
    placement_pair = len(args) == 2 and args[0] == '--worker-placement-pair'
    if args and not (placement_pair or (len(args) == 1 and args[0] in single_modes) or
                     (len(args) == 3 and args[0] in frame_modes) or
                     (len(args) == 4 and args[0] == '--mesa-client')):
        sys.exit('Usage: run_vsync_pair.py [--admit-only | --vsync-on | --vsync-off | '
                 '--sheet-fences | {--wayland-frames|--wayland-frames-off} WAYLAND_ELF SUBMIT_SO | '
                 '--mesa-client WAYLAND_ELF SUBMIT_SO EGL_VENDOR_SO | --worker-placement-pair FRAME_AGENT_JAR]')
    signal.signal(signal.SIGTERM, interrupted)
    # Scope the lock to this experiment and keep QEMU admission separate.
    with (case / 'perf/vsync-run.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        admission(wait=args != ['--admit-only'])
        if args == ['--admit-only']:
            print('KVM admission passed', flush=True)
            return
        if placement_pair:
            frame_agent = Path(args[1]).resolve(strict=True)
            default = case / 'placement-default-vsync-off-verified'
            ap = case / 'placement-ap-vsync-off-verified'
            if ap.is_dir() and not default.is_dir():
                raise ValueError('The retained AP sample has no earlier default sample')
            if default.is_dir() and not ap.is_dir():
                previous = read(default, 'identity.json')
                previous_host = read(default, 'live-verified.json')
                host_module, host_digest = distribution_virgl()
                pins = read(case / 'perf/worker-placement-untraced', 'kernels.json')
                if (previous[AGENT] != hashlib.sha256(frame_agent.read_bytes()).hexdigest() or
                        previous['/system/kernel.krl'] != pins['kernel_sha256']['default'] or
                        (previous_host['module'], previous_host['module_sha256']) != (str(host_module), host_digest)):
                    raise ValueError('The retained default sample uses different measurement inputs')
            if not default.is_dir():
                default = run_arm(False, placement='default', frame_agent=frame_agent)
            if not ap.is_dir():
                ap = run_arm(False, placement='ap', frame_agent=frame_agent)
            pair = compare_placement(default, ap, frame_agent)
            write(case / 'perf/worker-placement-untraced', 'pair.json', pair)
            print(json.dumps(pair, indent=2), flush=True)
            return
        if args == ['--sheet-fences']:
            run_arm(True, sheet_fences=True)
            return
        if args and args[0] in single_arms:
            run_arm(single_arms[args[0]])
            return
        if args and args[0] == '--mesa-client':
            wayland, library, egl = (Path(path).resolve(strict=True) for path in args[1:])
            run_arm(False, (wayland, library), egl=egl)
            return
        if args:
            run_arm(frame_modes[args[0]], [Path(path).resolve(strict=True) for path in args[1:]])
            return
        a = case / 'vsync-on-verified'
        if not a.exists():
            a = run_arm(True)
        b = case / 'vsync-off-verified'
        if not b.exists():
            b = run_arm(False)
        pair = compare(a, b, sealed)
        write(case / 'perf', 'vsync-pair.json', pair)
        print(json.dumps(pair, indent=2), flush=True)


if __name__ == '__main__':
    try:
        main()
    except (KeyboardInterrupt, RuntimeError, ValueError) as error:
        sys.exit(str(error) or 'Cancelled VSync pair')
