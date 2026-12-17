#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Change one option and qualify native Minecraft pacing samples."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import re
import statistics
import time


OPTIONS = '/users/guiapp/.local/share/minecraft/1.20.4/options.txt'
LAUNCHER = '/usr/bin/minecraft-client17'
# Minecraft adds a leading space to the optional VSync marker, but not to
# the "fancy" suffix. Without the marker, the unspaced text is "120fancy".
F3 = re.compile(r'\d+ fps T: 120(?: +(?P<vsync>vsync))? *fancy +fancy-clouds B:')
POSITION = (-41.007, 67.0, 71.3)


def wait_for_idle_host(snapshot, require_clear, seconds=45):
    """Allow a short host activity burst to pass before opening the staged disk."""
    deadline = time.monotonic() + seconds
    while True:
        state = snapshot()
        try:
            return require_clear(state)
        except RuntimeError:
            remaining = deadline - time.monotonic()
            if state['root_lock_present'] or remaining <= 0:
                raise
            time.sleep(min(3, remaining))


def native_launcher(reference, expected_sha256):
    payload = (reference / 'native-launcher').read_bytes()
    if hashlib.sha256(payload).hexdigest() != expected_sha256:
        raise ValueError('The native launcher differs from the qualified used-ring baseline')
    return payload


def options_for(reference, enabled):
    lines = reference.split(b'\n')
    pinned = {b'enableVsync': b'true', b'maxFps': b'120',
              b'renderDistance': b'12', b'simulationDistance': b'12'}
    for key, value in pinned.items():
        matches = [index for index, line in enumerate(lines) if line.startswith(key + b':')]
        if len(matches) != 1 or lines[matches[0]] != key + b':' + value:
            raise ValueError(f'Expected one sealed value for {key.decode()}')
        if key == b'enableVsync' and not enabled:
            lines[matches[0]] = key + b':false'
    return b'\n'.join(lines)


def f3_confirms_swap_setting(samples, enabled):
    return bool(samples) and all(
        (marker := F3.match(sample['fps_line'])) and bool(marker['vsync']) == enabled for sample in samples)


def sample_errors(measurement, vm, enabled, *, traced=False, allow_contended_trace=False):
    errors = []
    if traced and ('trace_window' not in measurement or any(
            key.endswith('_error') for key in measurement['trace_window']) or
            'disabled' not in measurement['trace_window']):
        errors.append('The QEMU sampling trace was not recorded successfully')
    if not traced and 'trace_window' in measurement:
        errors.append('QEMU tracing was enabled')
    if 'frame_time_clock_error' in measurement:
        errors.append('Could not align the guest frame clock with the F3 window: ' +
                      measurement['frame_time_clock_error'])
    duration = measurement['duration_seconds']
    samples = measurement['samples']
    if (not 59.9 <= duration <= 60.5 or not measurement['complete_scene_samples'] or len(samples) != 20 or
            samples[-1]['host_ns'] - samples[0]['host_ns'] < 55_000_000_000):
        errors.append('Expected 20 readings across a complete 60-second sample')
    for sample in samples:
        coords, camera = sample.get('coords'), sample.get('camera')
        if (sample['header'] != 'Minecraft 1.20.4 (1.20.4/vanilla)' or sample['render_distance'] != 12 or
                sample['chunks_visible'] != 383 or sample['pending_compiles'] or sample['pending_uploads'] or
                not coords or len(coords) != 3 or not math.dist(coords, POSITION) < .02 or
                not camera or len(camera) != 2 or not all(abs(value) < .11 for value in camera)):
            errors.append('F3 scene or chunk state changed')
            break
    if not f3_confirms_swap_setting(samples, enabled):
        errors.append('F3 did not confirm the expected swap setting and 120 FPS limit')
    statuses = measurement['host_observations']
    identity = vm['pid'], vm['start_ticks']
    if len(statuses) < 4 or any(
            status['root_lock_present'] or
            sum((row['pid'], row['start_ticks']) == identity for row in status['linux_vms']) != 1
            for status in statuses):
        errors.append('Host observations are incomplete, locked or belong to a different QEMU process')
    elif not (traced and allow_contended_trace) and (
            not measurement['eligible'] or measurement['host_contended'] or any(
                status['windows_vms'] or status['active_peer_test_jobs'] or status['build_or_archive_jobs'] or
                len(status['linux_vms']) != 1 for status in statuses)):
        errors.append('Host activity disqualified the sample')
    return errors


def retry_same_scene(trial, report, snapshot_host, *, attempts=2):
    """Keep the first qualifying sample. Preserve rejected evidence in this VM."""
    enabled = trial.prepared['guest_vsync']
    if type(enabled) is not bool:
        raise ValueError('Missing VSync state in the staged trial')
    traced = trial.prepared.get('wayland_frame_timing', False)
    if traced:
        # The QEMU log covers one sampling window. Do not mix trace windows.
        return report
    for index in range(attempts):
        if report is None:
            return None
        errors = sample_errors(report, trial.vmid, enabled)
        if not errors:
            return report
        # The scene is already loaded. Give a transient host job time to
        # finish before paying for another build, login and world load.
        deadline = time.monotonic() + 120
        while trial.alive():
            host = snapshot_host()
            if host['root_lock_present']:
                return report
            if trial.clear_performance_host(host):
                break
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return report
            time.sleep(min(10, remaining))
        else:
            return report
        rejected = trial.work / f'rejected-vsync-sample-{index + 1}'
        rejected.mkdir()
        for name in ('measurement.json', 'stabilized-world.png'):
            (trial.work / name).rename(rejected / name)
        for image in trial.work.glob('f3-*.png'):
            image.rename(rejected / image.name)
        trial.stage('RETRYING_VSYNC_SAMPLE', attempt=index + 2, reasons=errors)
        retry = trial.measure_once(minimum_warmup=0, warmup_timeout=45)
        if retry is None:
            for path in rejected.iterdir():
                path.rename(trial.work / path.name)
            rejected.rmdir()
            return report
        report = retry
    return report


def normalized_command(run):
    command = json.loads((run / 'command.json').read_text())
    if any(argument in command for argument in ('-trace', '-d', '-D')):
        raise ValueError('Expected an untraced QEMU command')
    prepared = json.loads((run / 'prepared.json').read_text())
    disk = prepared['image']
    control = json.loads((run / 'control-location.json').read_text())['directory']
    output = Path(disk).parent / ('packaged' if prepared.get('scope') == 'fresh-packaged-demo' else 'candidate')
    name_index = command.index('-name') + 1
    if not re.fullmatch(r'XJ380-Minecraft-[0-9a-f]{32}', command[name_index]):
        raise ValueError('Unexpected QEMU test instance name')
    command[name_index] = '<instance>'
    return [value.replace(disk, '<disk>').replace(str(output) + '/', '<output>/')
            .replace(control + '/', '<control>/') for value in command]


def summarize(run, reference, enabled):
    def read(name):
        return json.loads((run / name).read_text())

    expected = options_for(reference, enabled)
    identity = read('identity.json')
    sha256 = hashlib.sha256(expected).hexdigest()
    if identity.get(OPTIONS) != sha256 or (run / 'desktop-game-options.txt').read_bytes() != expected:
        raise ValueError('Staged and post-shutdown Minecraft options do not match the chosen arm')
    prepared = read('prepared.json')
    if (prepared.get('guest_vsync') is not enabled or prepared.get('client_backend') != 'wayland' or
            not prepared.get('demo') or prepared.get('drm_ioctl_trace')):
        raise ValueError('Expected the untraced native Wayland Demo configuration')
    result = read('result.json')
    qmp = result['qmp']
    shutdown = qmp.get('shutdown') or {}
    if (not result['guest_poweroff'] or not result['client_normal_exit'] or not result['display_virgl'] or
            not result['ordinary_desktop_acceptance'] or result['readonly_fsck'] != 0 or
            result['qemu_exit'] != 0 or result['forced'] or result['runner_error'] or
            not qmp['closed'] or shutdown.get('data', {}).get('reason') != 'guest-shutdown'):
        raise ValueError('Expected a native GPU window and a normal client and guest shutdown')
    normalized_command(run)
    vm = read('live-verified.json')
    measurement = read('measurement.json')
    values = [sample['fps'] for sample in measurement['samples']]
    errors = sample_errors(measurement, vm, enabled)
    admission = read('host-admission.json')['before_qemu_spawn']['host_ns']
    stamp = shutdown['timestamp']
    guest_shutdown = (stamp['seconds'] * 1_000_000 + stamp['microseconds']) * 1000
    if not admission < measurement['start_ns'] < measurement['end_ns'] < guest_shutdown:
        raise ValueError('Sample times do not belong to this QEMU session')
    return {'guest_vsync': enabled, 'options_sha256': sha256, 'eligible': not errors,
            'reasons': errors, 'fps_samples': values, 'fps': {
                'median': statistics.median(values), 'min': min(values), 'max': max(values)} if values else None,
            'seconds': measurement['duration_seconds'], 'host_checks': len(measurement['host_observations']),
            'before_spawn_ns': admission, 'guest_shutdown_ns': guest_shutdown}


def compare(control, candidate, reference):
    def read(run, filename):
        return json.loads((run / filename).read_text())

    a, b = summarize(control, reference, True), summarize(candidate, reference, False)
    old, new = (read(run, 'identity.json') for run in (control, candidate))
    changed = [name for name in old if old[name] != new.get(name)]
    if len(old) != 94 or old.keys() != new.keys() or changed != [OPTIONS]:
        raise ValueError('The Minecraft options file must be the only modified guest input')
    for filename in ('inputs.json', 'host-gl.json'):
        if read(control, filename) != read(candidate, filename):
            raise ValueError(f'Both arms must use the same {filename}')
    if read(control, 'live-verified.json')['module_sha256'] != read(candidate, 'live-verified.json')['module_sha256']:
        raise ValueError('Both arms must use the same host VirGL module')
    if normalized_command(control) != normalized_command(candidate):
        raise ValueError('Both arms must use the same QEMU configuration')
    first, second = sorted((a, b), key=lambda arm: arm['before_spawn_ns'])
    if first['guest_shutdown_ns'] >= second['before_spawn_ns']:
        raise ValueError('VSync trials must run without overlap')
    eligible = a['eligible'] and b['eligible']
    return {'matching_guest_inputs': len(old) - 1, 'changed_guest_input': OPTIONS, 'eligible': eligible,
            'run_order': ['on' if arm['guest_vsync'] else 'off' for arm in (first, second)],
            'vsync_on': a, 'vsync_off': b, 'median_fps_change': b['fps']['median'] - a['fps']['median'] if eligible else None}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('reference_options', type=Path)
    parser.add_argument('vsync_on', type=Path)
    parser.add_argument('vsync_off', type=Path)
    args = parser.parse_args()
    print(json.dumps(compare(args.vsync_on, args.vsync_off, args.reference_options.read_bytes()), indent=2))
