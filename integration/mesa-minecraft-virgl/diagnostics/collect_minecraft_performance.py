"""Recompute the pinned Minecraft clock results from the preserved trial records."""

from hashlib import sha256
import json
import math
from pathlib import Path
import re
import sys


project = Path(sys.argv[1]).resolve(strict=True)
output = Path(sys.argv[2])
out = project / 'out'
root = out / 'minecraft-kvm-clock-pvclock-per-cpu.ytskp09s/perf/kvm-clock'
sys.path.insert(0, str(project / 'integration/mesa-minecraft-virgl/diagnostics'))
from minecraft_vsync import normalized_command


def read(path):
    return json.loads(path.read_text())


def hashes(directory, files):
    return {name: sha256((directory / name).read_bytes()).hexdigest() for name in files}


def trial(case, prefix='vsync-off'):
    matches = list(case.glob(f'{prefix}-ineligible-*')) + list(case.glob(f'{prefix}-verified'))
    assert len(matches) == 1, case
    return matches[0]


def summarize(path, *, render_distance=12, visible_chunks=383):
    m = read(path / 'measurement.json')
    r = read(path / 'result.json')
    a = read(path / 'reply-polling-audit.json')
    i = read(path / 'playability.json')
    audit = read(path / 'vsync-audit.json')
    serial = (path / 'serial.log').read_bytes()
    assert m['complete_scene_samples'] and m['f3_summary']['count'] == m['f3_summary']['quiet'] == 20
    assert m['f3_summary']['chunks'] == [visible_chunks]
    assert {sample['render_distance'] for sample in m['samples']} == {render_distance}
    assert a['variant'] == 'used-ring' and r['display_backend'] == 'wayland' and r['display_virgl']
    assert a['game_frame_counts']['gpu'] == a['game_frame_counts']['frames']
    assert a['game_frame_counts']['cpu'] == a['game_frame_counts']['capture_reads'] == 0
    assert a['java_normal_exit'] and a['java_exit_recorded_by_observer'] and a['guest_poweroff']
    assert a['qemu_exit'] == a['readonly_fsck'] == 0 and not r['forced'] and not r['runner_error']
    assert i['camera']['forward_signs'] and i['camera_reverse']['backward_signs']
    assert m['eligible'] == audit['eligible']

    other = []
    own_pid = read(path / 'qemu-pid.json')['pid']
    for check in m['host_observations']:
        other.append([{k: vm[k] for k in ('pid', 'start_ticks')} for vm in check['linux_vms'] if vm['pid'] != own_pid])
    return {
        'run': str(path.relative_to(project)), 'kernel_sha256': a['kernel'], 'seconds': m['duration_seconds'],
        'fps': audit['fps'], 'f3_readings': audit['fps_samples'], 'quiet_f3_readings': m['f3_summary']['quiet'],
        'performance_eligible': audit['eligible'], 'reasons': audit['reasons'],
        'other_qemu_processes_at_each_check': other,
        'min_available_memory_kib': min(x['available_memory_kib'] for x in m['host_observations']),
        'lifecycle': {
            'launch': 'ordinary desktop shortcut', 'movement_and_jump': i['movement']['before'] != i['movement']['after'],
            'forward_mouse_degrees': [round(value, 1) for value in i['camera']['delta']],
            'reverse_mouse_degrees': [round(value, 1) for value in i['camera_reverse']['delta']],
            'ui_audio': a['audio']['passed'], 'hda_dma_losses': serial.count(b'DMA progress stalled/lost'),
            'saved_position': a['retained_player_position'], 'saved_rotation': a['retained_player_rotation'],
            'normal_client_exit': a['java_normal_exit'], 'guest_poweroff': a['guest_poweroff'],
            'qemu_exit': a['qemu_exit'], 'read_only_ext4_fsck_exit': a['readonly_fsck'],
            'window_frames': a['game_frame_counts'],
        },
        'record_sha256': hashes(path, ('identity.json', 'inputs.json', 'measurement.json', 'result.json',
                                       'vsync-audit.json', 'playability.json', 'reply-polling-audit.json',
                                       'music-and-ui-sounds.json', 'serial.log', 'fsck.log')),
    }


def summarize_virgl_candidates():
    cases = {
        'two_chunk_control': 'minecraft-fast-two-chunks.i1n6u63u',
        'short_reply_probe': 'minecraft-virgl-short-replies.qdbmgbdo',
        'capture_bindings_and_fence_wake': 'minecraft-virgl-wake-bindings.6o4xvt3s',
        'lapic_4000hz': 'minecraft-lapic-4000hz.8yg78sae',
    }
    runs = {name: trial(out / case) for name, case in cases.items()}
    control = runs['two_chunk_control']
    control_ids = read(control / 'identity.json')
    command = normalized_command(control)
    host = read(control / 'host-gl.json')
    module = read(control / 'live-verified.json')['module_sha256']
    options = read(control.parent / 'performance-profile.json')
    kernel = '/system/kernel.krl'
    graphics = '/system/mod/graphics.sys'
    options_path = '/users/guiapp/.local/share/minecraft/1.20.4/options.txt'
    changes = {
        'two_chunk_control': set(),
        'short_reply_probe': {graphics},
        'capture_bindings_and_fence_wake': {kernel, graphics},
        'lapic_4000hz': {kernel, graphics},
    }
    assert len(control_ids) == 94

    def validate(run, changes, timer_hz):
        identities = read(run / 'identity.json')
        assert identities.keys() == control_ids.keys()
        assert {key for key in identities if identities[key] != control_ids[key]} == changes
        inputs, reference_inputs = read(run / 'inputs.json'), read(control / 'inputs.json')
        boot, reference_boot = inputs.pop('boot'), reference_inputs.pop('boot')
        assert inputs == reference_inputs
        assert (boot['binding_sha256'] != reference_boot['binding_sha256']) == (kernel in changes)
        assert normalized_command(run) == command and read(run / 'host-gl.json') == host
        assert read(run / 'live-verified.json')['module_sha256'] == module
        prepared = read(run / 'prepared.json')
        assert prepared['performance_probe_options'] == options and prepared['guest_vsync'] is False
        assert prepared['clock_trial']['sha256'] == identities[kernel] and prepared['clock_trial']['per_cpu']
        assert not prepared['drm_ioctl_trace']
        raw_options = (run / 'desktop-game-options.txt').read_bytes()
        assert sha256(raw_options).hexdigest() == identities[options_path]
        readback = dict(line.split(':', 1) for line in raw_options.decode().splitlines() if ':' in line)
        assert all(readback[key] == value for key, value in options.items())
        assert readback['enableVsync'] == 'false' and readback['maxFps'] == '120'
        calibration = read(run / 'lapic-calibration.json')
        assert calibration['timer_hz'] == timer_hz and {cpu['lapic_id'] for cpu in calibration['cpus']} == set(range(4))
        stats = summarize(run, render_distance=2, visible_chunks=34)
        assert 59.9 <= stats['seconds'] <= 60.5
        measurement = read(run / 'measurement.json')
        assert all('120fast' in sample['fps_line'] for sample in measurement['samples'])
        assert stats['f3_readings'] == [sample['fps'] for sample in measurement['samples']]
        return stats | {
            'guest_payloads_verified': len(identities),
            'changed_payloads_from_control': sorted(changes),
            'efi_binding_sha256': boot['binding_sha256'],
            'graphics_sha256': identities[graphics],
            'calibration': calibration,
        }

    results = {}
    for name, run in runs.items():
        results[name] = validate(run, changes[name], 4000 if name == 'lapic_4000hz' else 1000)
    short_perf = runs['short_reply_probe'].parent / 'perf'
    wake_perf = runs['capture_bindings_and_fence_wake'].parent / 'perf'
    timer_perf = runs['lapic_4000hz'].parent / 'perf'
    short = read(short_perf / 'short-replies-build.json')
    wake = read(wake_perf / 'wake-bindings-build.json')
    timer = read(timer_perf / 'kvm-clock/lapic-4000hz-build.json')
    assert short['control_sha256'] == wake['control_graphics_sha256'] == control_ids[graphics]
    assert wake['control_kernel_sha256'] == control_ids[kernel]
    assert short['sha256'] == results['short_reply_probe']['graphics_sha256']
    assert short['patch_sha256'] == hashes(short_perf, ('virgl-short-replies.patch',))['virgl-short-replies.patch']
    assert wake['graphics_sha256'] == results['capture_bindings_and_fence_wake']['graphics_sha256']
    assert wake['kernel_sha256'] == results['capture_bindings_and_fence_wake']['kernel_sha256']
    assert wake['patches'] == hashes(wake_perf.parent, tuple(wake['patches']))
    assert timer['control_kernel_sha256'] == wake['kernel_sha256']
    assert timer['kernel_sha256'] == results['lapic_4000hz']['kernel_sha256']
    assert timer['graphics_sha256'] == results['lapic_4000hz']['graphics_sha256'] == wake['graphics_sha256']
    assert timer['patch_sha256'] == hashes(timer_perf, ('kvm-clock/lapic-4000hz.patch',))['kvm-clock/lapic-4000hz.patch']
    assert 'PASS' in (timer_perf / 'kvm-clock/test-4000hz/result.log').read_text()

    strict_host = read(timer_perf / 'strict-host-before.json')
    assert strict_host['linux_vms'] and not strict_host['root_lock_present']
    display_mode = read(timer_perf / 'host-display-mode.json')
    assert display_mode['source'] == 'xrandr --current' and display_mode['refresh_hz'] > 0
    assert all(run['lifecycle']['ui_audio'] and not run['performance_eligible'] for run in results.values())
    wake_ids = read(runs['capture_bindings_and_fence_wake'] / 'identity.json')
    timer_ids = read(runs['lapic_4000hz'] / 'identity.json')
    assert {name for name in wake_ids if wake_ids[name] != timer_ids[name]} == {kernel}
    revisions = read(timer_perf / 'revisions.json')
    assert revisions['built_variants']['used-ring'] == timer_ids[graphics]
    return {
        'schema': 1, 'date': '2026-12-06',
        'scope': 'Minecraft 1.20.4 with Java 17 and native Wayland, private Fast graphics Demo runs',
        'control_evidence': 'xsk21-minecraft-kvm-clock-20261206.json',
        'separate_packaged_release_evidence': 'xsk21-minecraft-packaged-demo-20261205.json',
        'scene': {
            'window_pixels': [854, 480], 'visible_chunks': 34, 'position': [-41.007, 67.0, 71.3],
            'camera': [0.0, 0.0], 'vsync': False, 'fps_limit': 120, 'options': options,
        },
        'host': {
            'acceleration': 'KVM/VirtIO/VirGL', 'graphics': host, 'virgl_module_sha256': module,
            'strict_admission': strict_host, 'display_mode': display_mode,
            'display_mode_sha256': hashes(timer_perf, ('host-display-mode.json',))['host-display-mode.json'],
        },
        'candidate_base_revisions': {name: revisions[name] for name in ('product', 'provider')},
        'normalized_qemu_inputs_equal': True, 'world_hashes_identical': True,
        'short_reply_probe_build': short, 'capture_bindings_and_fence_wake_build': wake,
        'lapic_4000hz_build': timer, 'runs': results,
        'window_frame_scope': 'Whole client lifetime. The number of game frames presented in the F3 interval was not measured.',
        'gameplay_120_fps_verified': False, 'hd520_hardware_verified': False,
    }


def summarize_frame_pacing():
    from minecraft_frame_time import AGENT, LEDGER, summarize as summarize_frame_time
    from minecraft_vsync import LAUNCHER, OPTIONS

    cases = {
        'four_vcpu_control': ('minecraft-lapic-4000hz-frame-time.vh7xnmsu', 120, set()),
        'graphics_worker_reschedule': ('minecraft-graphics-worker-reschedule.3h1t1ov6', 120,
                                       {'/system/kernel.krl'}),
        'private_fence_used_ring': ('minecraft-private-fence-used-ring.djp_e4s8', 120,
                                    {'/system/mod/graphics.sys'}),
        'java_disable_yield': ('minecraft-lapic-java-yield.ekgmdwf_', 120, {LAUNCHER}),
        'uncapped': ('minecraft-lapic-uncapped._df17bv0', 260, {OPTIONS}),
    }
    runs = {name: trial(out / case, 'debug-overlay-vsync-off') for name, (case, _, _) in cases.items()}
    control = runs['four_vcpu_control']
    control_ids = read(control / 'identity.json')
    host_gl = read(control / 'host-gl.json')
    host_module = read(control / 'live-verified.json')['module_sha256']
    control_inputs = read(control / 'inputs.json')
    control_command = normalized_command(control)
    vcpu_index = control_command.index('-smp') + 1
    vcpus = 4
    profile = read(control.parent / 'performance-profile.json')
    assert len(control_ids) == 95 and control_command[vcpu_index] == str(vcpus)
    agent = sha256((control.parent / 'perf/frame-agent.jar').read_bytes()).hexdigest()
    assert control_ids[AGENT] == agent

    results = {}
    for name, run in runs.items():
        _, fps_limit, expected_changes = cases[name]
        ids = read(run / 'identity.json')
        assert ids.keys() == control_ids.keys()
        assert {path for path in ids if ids[path] != control_ids[path]} == expected_changes
        assert normalized_command(run) == control_command and read(run / 'host-gl.json') == host_gl
        assert read(run / 'live-verified.json')['module_sha256'] == host_module
        inputs = read(run / 'inputs.json')
        assert inputs['world'] == control_inputs['world'] and inputs['donor_inputs'] == control_inputs['donor_inputs']
        assert (inputs['boot'] != control_inputs['boot']) == ('/system/kernel.krl' in expected_changes)
        prepared = read(run / 'prepared.json')
        run_profile = profile if fps_limit == 120 else profile | {'maxFps': str(fps_limit)}
        assert prepared['performance_probe_options'] == run_profile and not prepared['guest_vsync']
        raw_options = (run / 'desktop-game-options.txt').read_bytes()
        assert sha256(raw_options).hexdigest() == ids[OPTIONS]
        assert f'maxFps:{fps_limit}\n'.encode() in raw_options
        assert b'enableVsync:false\n' in raw_options
        if fps_limit == 260:
            control_options = (control / 'desktop-game-options.txt').read_bytes()
            assert control_options.count(b'maxFps:120\n') == 1
            assert raw_options == control_options.replace(b'maxFps:120\n', b'maxFps:260\n')
        assert prepared['clock_trial']['sha256'] == ids['/system/kernel.krl']
        calibration = read(run / 'lapic-calibration.json')
        assert calibration['timer_hz'] == 4000 and {cpu['lapic_id'] for cpu in calibration['cpus']} == set(range(vcpus))

        result = summarize(run, render_distance=2, visible_chunks=34)
        assert result['lifecycle']['ui_audio'] and result['lifecycle']['movement_and_jump']
        raw = read(run / 'debug-overlay-frame-time.json')
        off = read(run / 'measurement-debug-overlay-off.json')
        assert off['debug_overlay'] is False and len(off['host_observations']) == 4
        cap_label = 'inffast' if fps_limit == 260 else f'{fps_limit}fast'
        on = read(run / 'measurement.json')
        assert all(f' fps T: {cap_label} B:' in sample['fps_line'] for sample in on['samples'])
        for scene in (off['scene_before'], off['scene_after']):
            assert scene['coords'] == [-41.007, 67.0, 71.3] and scene['camera'] == [0.0, 0.0]
            assert scene['chunks_visible'] == 34 and scene['render_distance'] == 2
            assert f' fps T: {cap_label} B:' in scene['fps_line']
            assert scene['pending_compiles'] == scene['pending_uploads'] == 0
        timings = {}
        for label, measurement in (('debug_overlay_on', on), ('debug_overlay_off', off)):
            sample = summarize_frame_time(run, measurement, target_fps=120)
            cadence = sample.pop('target_cadence')
            assert sample == raw[label] and 59_800 <= sample['sample_window_ms'] <= 60_100
            fps = 1000 * sample['sampled_intervals'] / sample['sampled_frame_time_ms']
            timings[label] = sample | {'average_fps': round(fps, 3), 'sample_mean_at_least_120_fps': fps >= 120,
                                       'target_cadence': cadence}
        assert timings['debug_overlay_off']['total_frames'] == result['lifecycle']['window_frames']['gpu']
        own_pid = read(run / 'qemu-pid.json')['pid']
        off_peer_qemu = [[{'pid': vm['pid'], 'start_ticks': vm['start_ticks']} for vm in check['linux_vms']
                          if vm['pid'] != own_pid] for check in off['host_observations']]
        results[name] = result | {
            'qemu_vcpus': vcpus, 'lapic_calibration': calibration,
            'max_fps_option': fps_limit, 'fps_limit': None if fps_limit == 260 else fps_limit,
            'graphics_sha256': ids['/system/mod/graphics.sys'],
            'changed_guest_payloads_from_control': sorted(expected_changes),
            'frame_time': timings, 'overlay_off_other_qemu_processes_at_each_check': off_peer_qemu,
            'frame_time_record_sha256': hashes(run, ('debug-overlay-frame-time.json', 'measurement-debug-overlay-off.json',
                                                    Path(LEDGER).name, 'controller-events.jsonl',
                                                    'desktop-game-options.txt')),
        }

    dispatch_perf = runs['graphics_worker_reschedule'].parent / 'perf'
    dispatch_build = read(dispatch_perf / 'graphics-worker-reschedule-build.json')
    dispatch = results['graphics_worker_reschedule']
    assert dispatch_build['control_kernel_sha256'] == control_ids['/system/kernel.krl']
    assert dispatch_build['kernel_sha256'] == dispatch['kernel_sha256']
    assert dispatch_build['graphics_sha256'] == dispatch['graphics_sha256']
    assert dispatch_build['patch_sha256'] == hashes(dispatch_perf, ('graphics-worker-reschedule.patch',))[
        'graphics-worker-reschedule.patch']
    fence_perf = runs['private_fence_used_ring'].parent / 'perf'
    fence_build = read(fence_perf / 'private-fence-build.json')
    fence = results['private_fence_used_ring']
    assert fence_build['control_graphics_sha256'] == control_ids['/system/mod/graphics.sys']
    assert fence_build['graphics_sha256'] == fence['graphics_sha256']
    assert fence_build['kernel_sha256'] == fence['kernel_sha256']
    assert fence_build['patch_sha256'] == hashes(fence_perf, ('virgl-private-fence-used-ring.patch',))[
        'virgl-private-fence-used-ring.patch']

    yield_run = runs['java_disable_yield']
    launcher = 'source/native-launcher'
    control_launcher = (control / launcher).read_bytes()
    trial_launcher = (yield_run / launcher).read_bytes()
    jvm_flags = b'-XX:+DontYieldALot -XX:+PrintCommandLineFlags'
    heap_argument = b'"-Xms${MINECRAFT_CLIENT_INITIAL_HEAP:-128m}" '
    assert control_launcher.count(heap_argument) == 1
    assert trial_launcher == control_launcher.replace(heap_argument, jvm_flags + b' ' + heap_argument)
    assert sha256(control_launcher).hexdigest() == control_ids[LAUNCHER]
    assert sha256(trial_launcher).hexdigest() == read(yield_run / 'identity.json')[LAUNCHER]
    printed_flags = next(line for line in (yield_run / 'desktop-client.log').read_bytes().splitlines()
                         if line.startswith(b'-XX:')).split()
    assert all(flag in printed_flags for flag in jvm_flags.split())
    results['java_disable_yield']['java_flags'] = jvm_flags.decode().split()
    results['java_disable_yield']['frame_time_record_sha256'].update(
        hashes(yield_run, (launcher, 'desktop-client.log')))

    def startup_timeout(run, cpus):
        serial = (run / 'serial.log').read_text(errors='replace')
        calibrations = sorted(map(int, re.findall(r'APIC timer: cpu=(\d+) initial=\d+ target_hz=4000 ', serial)))
        assert calibrations == list(range(cpus))
        assert f'clocksource: KVM pvclock; cpu_count={cpus} ' in serial
        assert read(run / 'result.json')['status'] == 'INTERRUPTED_RUNNER'
        assert read(run / 'controller-status.json')['error'] == (
            "RuntimeError('No verified original title after the desktop shortcut')")
        assert not (run / 'measurement.json').exists()
        launch = read(run / 'interrupted-launch-log-extraction.json')
        launch_log, = launch['logs']
        assert launch['read_only'] and hashes(run, (launch_log['path'],))[launch_log['path']] == launch_log['sha256']
        return {
            'run': str(run.relative_to(project)), 'lapic_4000hz_calibrated_cpus': calibrations, 'pvclock_cpus': cpus,
            'title_seen_before_timeout': False, 'game_frame_sample': None, 'launch_log': launch_log,
            'record_sha256': hashes(run, ('controller-events.jsonl', 'interruption.json', 'serial.log', 'result.json')),
        }

    eight = out / 'minecraft-lapic-eight-vcpus.gormfhpw/candidate'
    cmd = control_command[:]
    cmd[vcpu_index] = '8'
    assert read(eight / 'identity.json') == control_ids and read(eight / 'inputs.json') == control_inputs
    assert normalized_command(eight) == cmd and read(eight / 'host-gl.json') == host_gl
    assert read(eight / 'live-verified.json')['module_sha256'] == host_module
    intel = out / 'minecraft-lapic-intel-wslg.7x6gcxfm/candidate'
    assert read(intel / 'identity.json') == control_ids and read(intel / 'inputs.json') == control_inputs
    assert normalized_command(intel) == control_command
    assert read(intel / 'live-verified.json')['module_sha256'] == host_module
    intel_gl = read(intel / 'host-gl.json')
    assert intel_gl['renderer'] == 'D3D12 (Intel(R) Graphics)' and intel_gl['hardware_renderer']
    intel_startup = startup_timeout(intel, vcpus)
    intel_log = (intel / intel_startup['launch_log']['path']).read_bytes()
    assert b'OpenAL initialized on device OSS Default' in intel_log
    intel_startup.update(graphics=intel_gl, openal_device='OSS Default',
                         last_frame_sha256=hashes(intel, ('controller-last-frame.png',))['controller-last-frame.png'])
    revisions = read(control.parent / 'perf/revisions.json')
    return {
        'schema': 1, 'date': '2026-12-06',
        'scope': 'Native Wayland Minecraft 1.20.4 with Java 17, fixed-scene Demo performance replay',
        'replay_revisions': {key: revisions[key] for key in ('product', 'provider')},
        'separate_packaged_release_evidence': 'xsk21-minecraft-packaged-demo-20261205.json',
        'host': {'graphics': host_gl, 'virgl_module_sha256': host_module,
                 'display_mode': read(control.parent / 'perf/host-display-mode.json')},
        'scene': {'window_pixels': [854, 480], 'visible_chunks': 34, 'profile_options': profile,
                  'vsync': False, 'fps_limit': 120},
        'frame_agent_sha256': agent, 'guest_payloads_verified_per_vm': len(control_ids),
        'graphics_worker_reschedule_build': dispatch_build, 'private_fence_build': fence_build, 'runs': results,
        'eight_vcpu_startup': startup_timeout(eight, 8), 'intel_wslg_startup': intel_startup,
        'window_frame_scope': 'The GPU window count covers the client lifetime. The frame ledger covers the selected game frame intervals.',
        'gameplay_120_fps_verified': False, 'hd520_hardware_verified': False,
    }


def frame_windows(run):
    from minecraft_frame_time import summarize as summarize_frame_time

    windows = {}
    for label, filename in (('debug_overlay_on', 'measurement.json'),
                            ('debug_overlay_off', 'measurement-debug-overlay-off.json')):
        report = read(run / filename)
        result = summarize_frame_time(run, report, target_fps=120)
        cadence = result['target_cadence']
        full_seconds = cadence['frames_per_full_second']
        average_fps = 1000 * result['sampled_intervals'] / result['sampled_frame_time_ms']
        assert 59_800 <= result['sample_window_ms'] <= 60_100 and full_seconds
        windows[label] = result | {
            'average_fps': round(average_fps, 3),
            'all_full_seconds_meeting_target': len(full_seconds) == 59 and min(full_seconds) >= 120,
        }
    return windows


def summarize_fixed_save(paths):
    from minecraft_frame_time import LEDGER
    from minecraft_vsync import OPTIONS

    runs = [path.resolve(strict=True) for path in paths]
    assert len(runs) >= 2 and len(set(runs)) == len(runs) and all(run.parent.parent == out for run in runs)
    control = runs[0]
    control_ids = read(control / 'identity.json')
    control_inputs = read(control / 'inputs.json')
    control_profile = read(control / 'prepared.json')['performance_probe_options']
    control_module = read(control / 'live-verified.json')['module_sha256']
    saved_options = 'desktop-game-options.txt'
    control_options = (control / saved_options).read_bytes()
    host_gl = read(control / 'host-gl.json')
    command = normalized_command(control)
    assert len(control_ids) == 95 and b'enableVsync:false\n' in control_options
    assert control_profile['maxFps'] == '140'

    samples = []
    for run in runs:
        ids = read(run / 'identity.json')
        prepared = read(run / 'prepared.json')
        cap = prepared['performance_probe_options']['maxFps']
        expected_changes = {OPTIONS} if cap != control_profile['maxFps'] else set()
        assert ids.keys() == control_ids.keys() and read(run / 'inputs.json') == control_inputs
        assert {path for path in ids if ids[path] != control_ids[path]} == expected_changes
        assert normalized_command(run) == command and read(run / 'host-gl.json') == host_gl
        assert prepared['window_pixels'] == [640, 480] and prepared['guest_vsync'] is False
        assert prepared['performance_probe_options'] == control_profile | {'maxFps': cap}
        actual = (run / saved_options).read_bytes()
        assert sha256(actual).hexdigest() == ids[OPTIONS]
        assert actual == control_options.replace(b'maxFps:140\n', f'maxFps:{cap}\n'.encode(), 1)
        vm = read(run / 'live-verified.json')
        module = run.parent / 'qemu-modules/hw-display-virtio-gpu-gl.so'
        assert sha256(module.read_bytes()).hexdigest() == vm['module_sha256']
        fence = None
        if vm['module_sha256'] != control_module:
            fence = read(run.parent / 'fence-comparison.json')['host_virgl']
            assert fence['control_module_sha256'] == control_module
            assert fence['candidate_module_sha256'] == vm['module_sha256']

        on, off = (read(run / name) for name in ('measurement.json', 'measurement-debug-overlay-off.json'))
        assert off['debug_overlay'] is False
        solo_checks = []
        for check in off['host_observations']:
            vms = {(row['pid'], row['start_ticks']) for row in check['linux_vms']}
            assert (vm['pid'], vm['start_ticks']) in vms
            solo_checks.append(len(vms) == 1 and not any(check[key] for key in
                               ('root_lock_present', 'windows_vms', 'active_peer_test_jobs',
                                'build_or_archive_jobs')))
        assert len(solo_checks) == 4 and off['eligible'] == all(solo_checks)
        for scene in (*on['samples'], off['scene_before'], off['scene_after']):
            assert scene['coords'] == [-41.007, 67.0, 71.3] and scene['camera'] == [0.0, 0.0]
            assert scene['chunks_visible'] == 30 and scene['render_distance'] == 2
            assert scene['pending_compiles'] == scene['pending_uploads'] == 0
            assert f' fps T: {cap}fast B:' in scene['fps_line']

        stats = summarize(run, render_distance=2, visible_chunks=30)
        windows = frame_windows(run)
        assert all(frame['total_frames'] == stats['lifecycle']['window_frames']['gpu']
                   for frame in windows.values())
        panel_file = run / 'serial-panel-toggle.json'
        panel = read(panel_file) if panel_file.is_file() else None
        if panel:
            assert panel['panel_visible_before'] and panel['panel_visible_after'] is False
            assert (panel['qemu_pid'], panel['start_ticks']) == (vm['pid'], vm['start_ticks'])
        movement = read(run / 'playability.json')['movement']
        samples.append(stats | {
            'max_fps_option': int(cap), 'changed_guest_payloads': sorted(expected_changes),
            'host_virgl_module_sha256': vm['module_sha256'], 'host_fence_comparison': fence,
            'serial_panel_observation': panel, 'movement_height_delta': movement['after'][1] - movement['before'][1],
            'exclusive_host_checks_off': solo_checks, 'frame_time': windows,
            'frame_time_record_sha256': hashes(run, (saved_options, Path(LEDGER).name,
                                                    'measurement-debug-overlay-off.json', 'controller-events.jsonl')),
        })

    return {
        'schema': 1,
        'scope': 'Minecraft 1.20.4 and Java 17 native Wayland, fixed Demo save through the desktop shortcut',
        'separate_packaged_release_evidence': 'xsk21-minecraft-packaged-demo-20261205.json',
        'replay_revisions': read(control.parent / 'perf/revisions.json'),
        'scene': {'window_pixels': [640, 480], 'visible_chunks': 30, 'control_options': control_profile,
                  'vsync': False, 'world_sha256': control_inputs['world']},
        'host': {'graphics': host_gl, 'display_mode': read(control.parent / 'perf/host-display-mode.json')},
        'samples': samples,
        'gameplay_120_fps_verified': any(
            (off := run['frame_time']['debug_overlay_off'])['performance_eligible']
            and off['all_full_seconds_meeting_target'] and run['lifecycle']['ui_audio']
            and run['movement_height_delta'] > .15 for run in samples),
        'hd520_hardware_verified': False,
    }


def summarize_wayland_readiness(*, scanout_case=None, cap_case=None, dispatch_case=None, host_fence_case=None):
    from minecraft_frame_time import AGENT, LEDGER
    from minecraft_vsync import OPTIONS

    wayland = '/apps/system/wayland/wayland.elf'
    graphics = '/system/mod/graphics.sys'
    cases = {
        'timer_wait': ('minecraft-wayland-control.875oipdi', 120, 'timer_wait', set()),
        'socket_readiness': ('minecraft-wayland-ready.BAXAY8lK', 120, 'timer_wait', {wayland}),
        'socket_readiness_140_cap': ('minecraft-wayland-ready-140.0dcct2wv', 140, 'socket_readiness', {OPTIONS}),
    }
    if scanout_case:
        cases['compositor_60_hz'] = (scanout_case, 140, 'socket_readiness_140_cap', {graphics})
    if cap_case:
        cases['socket_readiness_160_cap'] = (cap_case, 160, 'socket_readiness_140_cap', {OPTIONS})
    if dispatch_case:
        cases['wayland_dispatch_yield'] = (dispatch_case, 140, 'socket_readiness_140_cap', {wayland})
    if host_fence_case:
        cases['host_virgl_fence_poll_250us'] = (host_fence_case, 160, 'socket_readiness_160_cap', set())
    runs = {name: trial(out / case, 'debug-overlay-vsync-off') for name, (case, *_) in cases.items()}
    control = runs['timer_wait']
    identities = read(control / 'identity.json')
    options = (control / 'desktop-game-options.txt').read_bytes()
    inputs = read(control / 'inputs.json')
    host_gl = read(control / 'host-gl.json')
    host_module = read(control / 'live-verified.json')['module_sha256']
    command = normalized_command(control)
    assert len(identities) == 95 and command[command.index('-smp') + 1] == '4'
    assert b'enableVsync:false\n' in options and options.count(b'maxFps:120\n') == 1
    profile = read(control.parent / 'performance-profile.json')
    build_case = runs['socket_readiness'].parent
    build = read(build_case / 'wayland-build.json')
    assert build['reference_elf_sha256'] == identities[wayland]
    assert build['reference_loadable_sha256'] == build['rebuilt_loadable_sha256']
    for name, key in (('socket-readiness.patch', 'patch_sha256'),
                      ('wayland-dispatch-tests.log', 'dispatch_test_sha256')):
        assert hashes(build_case, (name,))[name] == build[key]

    dispatch_build = None
    if dispatch_case:
        dispatch = runs['wayland_dispatch_yield'].parent
        dispatch_build = read(dispatch / 'dispatch-yield-build.json')
        assert dispatch_build['control_elf_sha256'] == build['candidate_elf_sha256']
        assert all(dispatch_build[key] == build[key] for key in ('base_product', 'base_provider'))
        for name, key in (('wayland-dispatch-yield.patch', 'patch_sha256'),
                          ('dispatch-tests.log', 'dispatch_test_sha256')):
            assert hashes(dispatch, (name,))[name] == dispatch_build[key]

    host_fence_build = None
    if host_fence_case:
        fence = runs['host_virgl_fence_poll_250us'].parent
        host_fence_build = read(fence / 'host-virgl-fence-build.json')
        module_path = 'qemu-modules/hw-display-virtio-gpu-gl.so'
        assert host_fence_build['control_period_ns'] == 1_000_000
        assert host_fence_build['candidate_period_ns'] == 250_000
        assert host_fence_build['control_module_sha256'] == host_module
        assert host_fence_build['candidate_module_sha256'] != host_module
        assert hashes(fence, (module_path,))[module_path] == host_fence_build['candidate_module_sha256']

    results = {}
    for name, (_, limit, reference_name, expected_changes) in cases.items():
        run = runs[name]
        reference = runs[reference_name]
        reference_ids = read(reference / 'identity.json')
        ids = read(run / 'identity.json')
        assert ids.keys() == reference_ids.keys()
        assert {key for key in ids if ids[key] != reference_ids[key]} == expected_changes
        assert read(run / 'inputs.json') == inputs and normalized_command(run) == command
        assert read(run / 'host-gl.json') == host_gl
        selected_module = (host_fence_build['candidate_module_sha256']
                           if name == 'host_virgl_fence_poll_250us' else host_module)
        assert read(run / 'live-verified.json')['module_sha256'] == selected_module
        assert ids[AGENT] == identities[AGENT]
        if name != 'timer_wait':
            selected_build = dispatch_build if name == 'wayland_dispatch_yield' else build
            assert ids[wayland] == selected_build['candidate_elf_sha256']
        prepared = read(run / 'prepared.json')
        assert not prepared['guest_vsync'] and prepared['clock_trial']['per_cpu']
        assert prepared['clock_trial']['sha256'] == ids['/system/kernel.krl']
        assert prepared['performance_probe_options'] == (profile if limit == 120 else profile | {'maxFps': str(limit)})
        options_file = 'desktop-game-options.txt'
        actual = (run / options_file).read_bytes()
        assert sha256(actual).hexdigest() == ids[OPTIONS]
        assert actual == options.replace(b'maxFps:120\n', f'maxFps:{limit}\n'.encode())
        calibration = read(run / 'lapic-calibration.json')
        assert calibration['timer_hz'] == 4000 and {cpu['lapic_id'] for cpu in calibration['cpus']} == set(range(4))

        stats = summarize(run, render_distance=2, visible_chunks=34)
        assert stats['lifecycle']['movement_and_jump']
        on = read(run / 'measurement.json')
        off = read(run / 'measurement-debug-overlay-off.json')
        assert off['debug_overlay'] is False and len(off['host_observations']) == 4
        for scene in (*on['samples'], off['scene_before'], off['scene_after']):
            assert f' fps T: {limit}fast B:' in scene['fps_line']
            assert scene['coords'] == [-41.007, 67.0, 71.3] and scene['camera'] == [0.0, 0.0]
            assert scene['chunks_visible'] == 34 and scene['render_distance'] == 2
            assert scene['pending_compiles'] == scene['pending_uploads'] == 0
        windows = frame_windows(run)
        assert all(window['total_frames'] == stats['lifecycle']['window_frames']['gpu'] for window in windows.values())
        own_pid = read(run / 'qemu-pid.json')['pid']
        off_peers = [[{key: vm[key] for key in ('pid', 'start_ticks')} for vm in check['linux_vms']
                      if vm['pid'] != own_pid] for check in off['host_observations']]
        results[name] = stats | {
            'comparison_reference': str(reference.relative_to(project)),
            'changed_guest_payloads': sorted(expected_changes),
            'world_sha256': inputs['world'],
            'wayland_sha256': ids[wayland],
            'graphics_sha256': ids[graphics],
            'max_fps_option': limit,
            'lapic_calibration': calibration,
            'frame_time': windows,
            'overlay_off_peer_qemu': off_peers,
            'frame_time_record_sha256': hashes(run, (options_file, Path(LEDGER).name,
                                                    'measurement-debug-overlay-off.json', 'controller-events.jsonl')),
        }

    revisions = read(control.parent / 'perf/revisions.json')
    report = {
        'schema': 1,
        'scope': 'Minecraft 1.20.4, Java 17, native Wayland, identical fixed-world replay',
        'replay_revisions': {key: revisions[key] for key in ('product', 'provider')},
        'separate_packaged_release_evidence': 'xsk21-minecraft-packaged-demo-20261205.json',
        'host': {'graphics': host_gl, 'virgl_module_sha256': host_module,
                 'display_mode': read(control.parent / 'perf/host-display-mode.json')},
        'scene': {'window_pixels': [854, 480], 'visible_chunks': 34, 'profile_options': profile,
                  'vsync': False, 'qemu_vcpus': 4},
        'guest_payloads_verified_per_vm': len(identities),
        'wayland_build': build,
        'runs': results,
        'gameplay_120_fps_verified': any(
            (off := run['frame_time']['debug_overlay_off'])['performance_eligible']
            and off['all_full_seconds_meeting_target'] and run['lifecycle']['ui_audio']
            for run in results.values()),
        'hd520_hardware_verified': False,
    }
    if scanout_case:
        scanout = runs['compositor_60_hz'].parent
        scanout_build = read(scanout / 'scanout-60hz-build.json')
        assert scanout_build['control_graphics_sha256'] == results['socket_readiness_140_cap']['graphics_sha256']
        assert scanout_build['graphics_sha256'] == results['compositor_60_hz']['graphics_sha256']
        assert scanout_build['patch_sha256'] == hashes(scanout, ('scanout-60hz.patch',))['scanout-60hz.patch']
        assert scanout_build['graphics_abi_matches']
        report['compositor_60_hz_build'] = scanout_build
    if dispatch_build:
        report['wayland_dispatch_yield_build'] = dispatch_build
    if host_fence_build:
        report['host_virgl_fence_build'] = host_fence_build
    return report


def packaged_performance(run):
    from minecraft_frame_time import LEDGER
    from packaged_demo import jump_observed

    prepared = read(run / 'prepared.json')
    audit = read(run / 'packaged-demo-audit.json')
    result = read(run / 'result.json')
    assert prepared['scope'] == audit['scope'] == 'fresh-packaged-demo' and prepared['unseeded']
    assert result['gameplay_acceptance'] and result['client_normal_exit'] and not result['forced']
    assert result['display_backend'] == 'wayland' and result['display_virgl']
    assert result['qemu_exit'] == result['readonly_fsck'] == audit['readonly_fsck'] == 0
    assert result['guest_poweroff'] and audit['guest_poweroff'] and audit['fps_sample']
    assert result['qmp']['shutdown']['data'] == {'guest': True, 'reason': 'guest-shutdown'}
    assert audit['entrypoint'] == '/apps/minecraft-demo17.desktop'
    audio = read(run / 'music-and-ui-sounds.json')
    audio_matches = len(audio['matches'])
    assert audio['passed'] is (audio_matches >= 2)
    ui_audio = audio['passed'] and audit['audio_device'] == 'OSS Default'

    control = read(run.parent / 'profile-identity.json')
    identities = read(run / 'identity.json')
    assert identities == control['disk_readback']
    assert prepared['image_sha256'] == audit['image_before_boot']
    assert result['final_image_sha256'] == audit['image_after_shutdown']
    options = prepared['performance_options']
    viewport = prepared.get('window_pixels', [854, 480])
    assert viewport == control.get('window_pixels', [854, 480])
    assert options == control['performance_options'] and options['enableVsync'] == 'false'
    options_file = 'desktop-game-options.txt'
    options_on_disk = dict(line.split(':', 1) for line in (run / options_file).read_text().splitlines() if ':' in line)
    for name, value in options.items():
        # The accessibility welcome screen clears this setting after it is dismissed.
        assert options_on_disk[name] == ('false' if name == 'onboardAccessibility' else value)

    measurements = read(run / 'measurement.json')
    assert measurements['complete_scene_samples'] and measurements['f3_summary']['quiet'] == 20
    off = read(run / 'measurement-debug-overlay-off.json')
    assert off['debug_overlay'] is False
    scenes = (*measurements['samples'], off['scene_before'], off['scene_after'])
    chunks = {scene['chunks_visible'] for scene in scenes}
    assert len(chunks) == 1
    position = {key: off['scene_before'][key] for key in ('coords', 'camera')}
    for scene in scenes:
        assert all(scene[key] == value for key, value in position.items())
        assert scene['render_distance'] == int(options['renderDistance'])
        assert scene['pending_compiles'] == scene['pending_uploads'] == 0
        assert f" fps T: {options['maxFps']}fast B:" in scene['fps_line']

    windows = frame_windows(run)
    recorded = read(run / 'packaged-game-frames.json')
    recomputed = windows['debug_overlay_off'].copy()
    del recomputed['all_full_seconds_meeting_target']
    assert round(recorded.pop('average_fps'), 3) == recomputed.pop('average_fps')
    assert recorded == recomputed
    window = audit['wayland_window']
    assert window['frames'] == window['gpu'] == windows['debug_overlay_off']['total_frames']
    assert window['cpu'] == window['capture_reads'] == 0
    assert all(delta > 0 for delta in audit['mouse_delta_forward'])
    assert all(delta < 0 for delta in audit['mouse_delta_reverse'])
    playability = read(run / 'playability.json')
    spawn_x, _, spawn_z = audit['spawn']['coords']
    moved_x, _, moved_z = playability['movement']['coords']
    assert math.hypot(moved_x - spawn_x, moved_z - spawn_z) > .5
    jumped = jump_observed(playability)

    serial = (run / 'serial.log').read_text(errors='replace')
    command = normalized_command(run)
    vcpus = int(command[command.index('-smp') + 1])
    calibrated = set(re.findall(r'APIC timer: cpu=(\d+) initial=\d+ target_hz=4000 ', serial))
    assert calibrated == {str(cpu) for cpu in range(vcpus)}
    assert f'clocksource: KVM pvclock; cpu_count={vcpus} ' in serial
    vm = read(run / 'live-verified.json')
    peers = []
    for check in off['host_observations']:
        assert sum((row['pid'], row['start_ticks']) == (vm['pid'], vm['start_ticks'])
                   for row in check['linux_vms']) == 1
        peers.append([{k: row[k] for k in ('pid', 'start_ticks')} for row in check['linux_vms']
                      if row['pid'] != vm['pid']])
    assert len(peers) == 4
    assert not (any(peers) and off['eligible'])
    host = {'graphics': read(run / 'host-gl.json'), 'virgl_module_sha256': vm['module_sha256'],
            'overlay_off_peer_qemu': peers}
    source = control['source']
    if 'launcher_source_sha256' in source:
        launcher_source = '/usr/share/minecraft-client/1.20.4/Xj380MinecraftClient.java'
        assert source == read(run.parent / 'source.json')
        assert identities[launcher_source] == source['launcher_source_sha256']
    options_pin = source.get('trial_options', {})
    assert options_pin.get('qemu_vcpus', vcpus) == vcpus
    if 'files' in source:
        assert source == read(run.parent / 'source.json')
        source = {name: value for name, value in source.items() if name != 'files'}
        source['manifest_sha256'] = hashes(run.parent, ('source.json',))['source.json']
    if 'host_fence_period_us' in options_pin:
        module_path = 'qemu-modules/hw-display-virtio-gpu-gl.so'
        assert hashes(run.parent, (module_path,))[module_path] == vm['module_sha256'] == options_pin['host_module_sha256']
        assert options_pin['max_fps'] == int(options['maxFps'])
        scripts = hashes(run.parent, ('control_ab.py', 'packaged_demo.py'))
        for name, key in (('control_ab.py', 'controller_sha256'), ('packaged_demo.py', 'audit_sha256')):
            if key in options_pin:
                assert scripts[name] == options_pin[key]
        host['fence_period_us'] = options_pin['host_fence_period_us']
        if options_pin.get('serial_panel_hidden_before_sampling'):
            panel = read(run / 'serial-panel-toggle.json')
            assert (panel['qemu_pid'], panel['start_ticks']) == (vm['pid'], vm['start_ticks'])
            assert panel['panel_visible_before'] is True and panel['panel_visible_after'] is False
            host['serial_panel_observation'] = panel
        fence_pin = run.parent / 'host-virgl-fence-build.json'
        if fence_pin.is_file():
            build = read(fence_pin)
            assert build['candidate_period_ns'] == 1000 * host['fence_period_us']
            assert build['candidate_module_sha256'] == vm['module_sha256']
            host['fence_build'] = build
    scene = {'position': position, 'visible_chunks': chunks.pop(), 'options': options,
             'window_pixels': viewport, 'qemu_vcpus': vcpus, 'lapic_timer_hz': 4000}
    if 'fixed_world' in control:
        fixture = control['fixed_world']
        assert fixture == read(run.parent / 'fixed-world.json')
        world_hash = hashes(run.parent, ('fixed-world.json',))['fixed-world.json']
        if 'fixture' in source:
            world_source = (project / source['fixture']).resolve(strict=True)
            assert world_source.parent == out
            assert world_hash == hashes(world_source, ('fixed-world.json',))['fixed-world.json']
            for name, digest in fixture['files'].items():
                relative = Path(name).relative_to('/users/guiapp/.local/share/minecraft/1.20.4/saves')
                assert hashes(run.parent, (relative,))[relative] == digest
        else:
            assert world_hash == options_pin['fixed_world']
        assert math.dist(position['coords'], fixture['position']) < .02
        assert math.dist(position['camera'], fixture['camera']) < .11
        scene['fixture_archive_sha256'] = fixture['archive_sha256']
    return {
        'run': str(run.relative_to(project)),
        'source': source,
        'guest_payloads_verified': len(identities),
        'changed_payloads_from_release': control['changed_payloads_from_release'],
        'kernel_sha256': identities['/system/kernel.krl'],
        'image_before_boot_sha256': prepared['image_sha256'],
        'efi_binding_sha256': prepared['boot_binding_sha256'],
        'scene': scene,
        'host': host,
        'f3_readings': [scene['fps'] for scene in measurements['samples']],
        'frame_time': windows,
        'lifecycle': {'entrypoint': audit['entrypoint'], 'first_account': audit['first_account'],
                      'movement': True, 'movement_and_jump': jumped,
                      'mouse_delta_forward': audit['mouse_delta_forward'],
                      'mouse_delta_reverse': audit['mouse_delta_reverse'],
                      'audio_device': audit['audio_device'], 'ui_audio': ui_audio,
                      'ui_audio_matches': audio_matches, 'saved_position': audit['position_saved'],
                      'saved_rotation': audit['orientation_saved'], 'normal_java_exit': True,
                      'guest_poweroff': True, 'qemu_exit': 0, 'read_only_ext4_fsck_exit': 0,
                      'window_frames': window,
                      'hda_dma_losses': serial.count('DMA progress stalled/lost')},
        'record_sha256': hashes(run, ('prepared.json', 'identity.json', 'packaged-demo-audit.json',
                                     'packaged-game-frames.json', 'result.json', 'measurement.json',
                                     'measurement-debug-overlay-off.json', 'playability.json',
                                     'music-and-ui-sounds.json', options_file, Path(LEDGER).name,
                                     'controller-events.jsonl', 'serial.log', 'fsck.log')),
    }


def compare_packaged_kernels(control, candidate):
    kernel = '/system/kernel.krl'
    control_ids, candidate_ids = (read(run / 'identity.json') for run in (control, candidate))
    assert control_ids.keys() == candidate_ids.keys()
    assert {path for path in control_ids if control_ids[path] != candidate_ids[path]} == {kernel}
    command = normalized_command(control)
    assert command == normalized_command(candidate)
    assert read(control / 'host-gl.json') == read(candidate / 'host-gl.json')
    module_hash = read(control / 'live-verified.json')['module_sha256']
    assert module_hash == read(candidate / 'live-verified.json')['module_sha256']
    source, port = (read(run.parent / 'source.json') for run in (control, candidate))
    if source.get('mode') == 'current' and port.get('mode') == 'replay-kernel':
        payload = 'out/kernel.krl'
        replacement = {payload: candidate_ids[kernel]}
        assert source['replaced_payloads'] == {}
        assert port == source | {
            'mode': 'replay-kernel',
            'replaced_payloads': replacement,
            'payloads': source['payloads'] | replacement,
        }
        settings = source['trial_options']
        firmware = Path(command[command.index('-bios') + 1])
        assert hashes(firmware.parent, (firmware.name,))[firmware.name] == settings['ovmf_sha256']
        assert source['payloads'][payload] == control_ids[kernel]
        assert settings['host_module_sha256'] == module_hash
        replay = (project / source['source_replay']).resolve(strict=True)
        assert replay.parent == out and read(replay / 'build.json')['payloads'][payload] == candidate_ids[kernel]
        assert read(control.parent / 'fixed-world.json') == read(candidate.parent / 'fixed-world.json')
        for run in (control, candidate):
            scripts = hashes(run.parent, ('control_ab.py', 'observe_ab.py'))
            assert scripts['control_ab.py'] == settings['controller_sha256']
            assert scripts['observe_ab.py'] == settings['observer_sha256']
        return {
            'control': str(control.relative_to(project)),
            'candidate': str(candidate.relative_to(project)),
            'changed_guest_payloads': [kernel],
            'normalized_qemu_inputs_equal': True,
            'world_input': 'Both guests loaded the same fixed Demo save.',
            'trial_options': settings,
        }
    new_patches = port['patches'].keys() - source['patches'].keys()
    if new_patches == {'unix-stream-poll-notification.patch'}:
        regression_log = 'poll-tests.log'
    elif new_patches == {'worker-placement-product.patch', 'worker-placement-provider.patch'}:
        regression_log = 'worker-tests.log'
    else:
        raise ValueError(f'Unexpected packaged kernel changes: {sorted(new_patches)}')
    patch_digests = hashes(candidate.parent, sorted(new_patches))
    assert port == source | {'patches': source['patches'] | patch_digests}
    build = read(candidate.parent / 'build.json')
    assert build['control_kernel_sha256'] == control_ids[kernel]
    assert build['payloads']['out/kernel.krl'] == candidate_ids[kernel]
    return {
        'control': str(control.relative_to(project)),
        'candidate': str(candidate.relative_to(project)),
        'changed_guest_payloads': [kernel],
        'normalized_qemu_inputs_equal': True,
        'world_input': 'The two fresh guests generated separate worlds at launch.',
        'build': build,
        'patch_sha256': patch_digests,
        'host_regression_log_sha256': hashes(candidate.parent, (regression_log,)),
    }


def summarize_packaged_performance(paths):
    runs = [path.resolve(strict=True) for path in paths]
    assert runs and len(set(runs)) == len(runs) and all(run.parent.parent == out for run in runs)
    samples = [packaged_performance(run) for run in runs]
    scope = 'Fresh packaged Minecraft 1.20.4 and Java 17 Demo launched through the native file manager'
    if any('fixture_archive_sha256' in run['scene'] for run in samples):
        scope = 'Packaged Minecraft 1.20.4 and Java 17 Demo loaded a fixed save through the native file manager'
    return {
        'schema': 1,
        'scope': scope,
        'separate_packaged_release_evidence': 'xsk21-minecraft-packaged-demo-20261205.json',
        'samples': samples,
        'kernel_comparisons': [compare_packaged_kernels(runs[0], run) for run in runs[1:]],
        'gameplay_120_fps_verified': any(
            (off := run['frame_time']['debug_overlay_off'])['performance_eligible']
            and off['average_fps'] >= 120
            and run['lifecycle']['movement_and_jump']
            and off['all_full_seconds_meeting_target'] and run['lifecycle']['ui_audio']
            for run in samples),
        'hd520_hardware_verified': False,
    }


if sys.argv[3:4] == ['--split-package-performance']:
    output.write_text(json.dumps(summarize_packaged_performance(map(Path, sys.argv[4:])), indent=2) + '\n')
    sys.exit(0)


if sys.argv[3:4] == ['--fixed-save-performance']:
    output.write_text(json.dumps(summarize_fixed_save(map(Path, sys.argv[4:])), indent=2) + '\n')
    sys.exit(0)


if sys.argv[3:4] == ['--wayland-followups']:
    import argparse

    parser = argparse.ArgumentParser(description='Recompute the matched Wayland follow-up trials')
    parser.add_argument('--scanout-case')
    parser.add_argument('--cap-case')
    parser.add_argument('--dispatch-case')
    parser.add_argument('--host-fence-case')
    args = parser.parse_args(sys.argv[4:])
    if args.host_fence_case and not args.cap_case:
        parser.error('--host-fence-case requires its 160 FPS control from --cap-case')
    cases = (args.scanout_case, args.cap_case, args.dispatch_case, args.host_fence_case)
    if not any(cases) or any(case and Path(case).name != case for case in cases):
        parser.error('Provide at least one private out directory name')
    report = summarize_wayland_readiness(scanout_case=args.scanout_case, cap_case=args.cap_case,
                                         dispatch_case=args.dispatch_case, host_fence_case=args.host_fence_case)
    output.write_text(json.dumps(report, indent=2) + '\n')
    sys.exit(0)


if sys.argv[3:] == ['--wayland-readiness']:
    output.write_text(json.dumps(summarize_wayland_readiness(), indent=2) + '\n')
    sys.exit(0)


if sys.argv[3:] == ['--frame-pacing']:
    output.write_text(json.dumps(summarize_frame_pacing(), indent=2) + '\n')
    sys.exit(0)


if sys.argv[3:] == ['--virgl-candidates']:
    output.write_text(json.dumps(summarize_virgl_candidates(), indent=2) + '\n')
    sys.exit(0)


b = trial(out / 'minecraft-kvm-clock-hpet.qylz_7yh')
a = trial(out / 'minecraft-kvm-clock-pvclock.riwn23a3')
ids_b = read(b / 'identity.json')
ids_a = read(a / 'identity.json')
assert len(ids_b) == 94 and ids_b.keys() == ids_a.keys()
changed = [p for p in ids_b if ids_b[p] != ids_a[p]]
assert changed == ['/system/kernel.krl']
in_b = read(b / 'inputs.json')
in_a = read(a / 'inputs.json')
boots = {'hpet': in_b.pop('boot'), 'pvclock': in_a.pop('boot')}
assert in_a == in_b and boots['hpet']['binding_sha256'] != boots['pvclock']['binding_sha256']
assert normalized_command(a) == normalized_command(b)
assert read(a / 'host-gl.json') == read(b / 'host-gl.json')
assert read(a / 'live-verified.json')['module_sha256'] == read(b / 'live-verified.json')['module_sha256']
build = read(root / 'build-comparison.json')
assert build['control_sha256'] == ids_b[changed[0]] and build['candidate_sha256'] == ids_a[changed[0]]
serial = (a / 'serial.log').read_text(errors='replace')
reads, hpet_cycles, kvm_cycles = map(int, re.search(
    r'clocksource: KVM pvclock; reads=(\d+) HPET_cycles=(\d+) KVM_cycles=(\d+)', serial).groups())

sodium = out / 'minecraft-sodium.3a63dcl4/candidate'
sm = read(sodium / 'measurement.json')
sr = read(sodium / 'result.json')
assert len(sm['samples']) == 20 and all(x['pending_compiles'] or x['pending_uploads'] for x in sm['samples'])
thread = out / 'minecraft-virgl-thread-sync.vuzrt0el/candidate'
thread_log = (thread / 'qemu.log').read_text(errors='replace')
assert 'XJ380 virgl thread sync: flags=0 result=0 poll_fd=' in thread_log
assert "Couldn't find current GLX or EGL context" in thread_log

p = trial(out / 'minecraft-kvm-clock-pvclock-per-cpu.ytskp09s')
ids_p = read(p / 'identity.json')
assert ids_p.keys() == ids_b.keys()
assert [name for name in ids_b if ids_b[name] != ids_p[name]] == changed
inputs_p = read(p / 'inputs.json')
boots['pvclock_per_vcpu'] = inputs_p.pop('boot')
assert inputs_p == in_b and len({value['binding_sha256'] for value in boots.values()}) == len(boots)
assert normalized_command(p) == normalized_command(b)
assert read(p / 'host-gl.json') == read(b / 'host-gl.json')
assert read(p / 'live-verified.json')['module_sha256'] == read(b / 'live-verified.json')['module_sha256']
pins = read(p.parent / 'perf/kvm-clock/pins.json')
assert pins['per_cpu'] and ids_p[changed[0]] == pins['sha256']
cpus, uncertainty = map(int, re.search(
    r'clocksource: KVM pvclock; cpu_count=(\d+) anchor_uncertainty_ns=(\d+)',
    (p / 'serial.log').read_text(errors='replace')).groups())
assert cpus == 4 and 0 <= uncertainty <= 100000

notify = trial(out / 'minecraft-virgl-fence-notify.o2r7c7nv')
assert read(notify / 'identity.json') == ids_p
assert read(notify / 'inputs.json') == read(p / 'inputs.json')
assert normalized_command(notify) == normalized_command(p)
assert read(notify / 'host-gl.json') == read(p / 'host-gl.json')
assert read(notify / 'live-verified.json')['module_sha256'] == read(p / 'live-verified.json')['module_sha256']
notify_config = read(notify / 'virgl-fence-notify.json')
probe_dir = notify.parent / 'perf'
assert notify_config['host_preload_sha256'] == hashes(probe_dir, ('libvirgl_fence_notify.so',))['libvirgl_fence_notify.so']
assert notify_config['notifications'] > 0
probe_logs = probe_dir / 'host-probe'
assert "Couldn't find current GLX or EGL context" in (probe_logs / 'thread-restore-clear.log').read_text()
assert 'retired 400 fences' in (probe_logs / 'thread-restore-clear-rebind.log').read_text()

timer = trial(out / 'minecraft-lapic-1000hz.7iawdthu')
ids_timer = read(timer / 'identity.json')
assert ids_timer.keys() == ids_p.keys()
assert [name for name in ids_timer if ids_timer[name] != ids_p[name]] == changed
timer_inputs = read(timer / 'inputs.json')
timer_boot = timer_inputs.pop('boot')
assert timer_inputs == in_b and timer_boot['binding_sha256'] != boots['pvclock_per_vcpu']['binding_sha256']
assert normalized_command(timer) == normalized_command(p)
assert read(timer / 'host-gl.json') == read(p / 'host-gl.json')
assert read(timer / 'live-verified.json')['module_sha256'] == read(p / 'live-verified.json')['module_sha256']
timer_calibration = read(timer / 'lapic-calibration.json')
assert timer_calibration['timer_hz'] == 1000
assert {cpu['lapic_id'] for cpu in timer_calibration['cpus']} == {0, 1, 2, 3}
timer_build = read(timer.parent / 'perf/kvm-clock/lapic-build.json')
assert timer_build['pinned_control_loaded_segment_match']
assert timer_build['rebuilds']['1000']['kernel_sha256'] == ids_timer[changed[0]]
timer_patch = hashes(timer.parent / 'perf/kvm-clock', ('lapic-1000hz.patch',))['lapic-1000hz.patch']
assert timer_build['patch_sha256'] == timer_patch

fast = trial(out / 'minecraft-fast-two-chunks.i1n6u63u')
fast_prepared = read(fast / 'prepared.json')
fast_options = read(fast.parent / 'performance-profile.json')
assert fast_prepared['performance_probe_options'] == fast_options
assert fast_prepared['guest_vsync'] is False
options_path = '/users/guiapp/.local/share/minecraft/1.20.4/options.txt'
ids_fast = read(fast / 'identity.json')
assert ids_fast.keys() == ids_timer.keys()
assert [name for name in ids_timer if ids_timer[name] != ids_fast[name]] == [options_path]
assert read(fast / 'inputs.json') == read(timer / 'inputs.json')
assert normalized_command(fast) == normalized_command(timer)
assert read(fast / 'host-gl.json') == read(timer / 'host-gl.json')
assert read(fast / 'live-verified.json')['module_sha256'] == read(timer / 'live-verified.json')['module_sha256']
fast_calibration = read(fast / 'lapic-calibration.json')
assert fast_calibration['timer_hz'] == 1000
assert {cpu['lapic_id'] for cpu in fast_calibration['cpus']} == {0, 1, 2, 3}
options_file = fast / 'desktop-game-options.txt'
assert ids_fast[options_path] == sha256(options_file.read_bytes()).hexdigest()
readback = dict(line.split(':', 1) for line in options_file.read_text().splitlines() if ':' in line)
assert all(readback[key] == value for key, value in fast_options.items())
assert readback['enableVsync'] == 'false' and readback['maxFps'] == '120'

report = {
    'schema': 1, 'date': '2026-12-06',
    'scope': 'Private Minecraft 1.20.4 and Java 17 native Wayland fixed-world tests',
    'performance_source': {'product': 'a0411a17b8377dbb664db3725750dcf388655176',
                           'provider': 'cab714dbba7a4bb291bff4a3e102cfcab92c6d2f',
                           'shared_xsk21': '01c8edf4f903968d4c73f567f8a7393db7e5164a',
                           'graphics_worker': 'preferred application processor'},
    'historical_performance_evidence': 'xsk21-minecraft-vsync-20261205.json',
    'separate_packaged_release_evidence': 'xsk21-minecraft-packaged-demo-20261205.json',
    'scene': {'window_pixels': [854, 480], 'render_distance': 12, 'visible_chunks': 383,
              'vsync': False, 'fps_limit': 120, 'camera': [0.0, 0.0], 'position': [-41.007, 67.0, 71.300]},
    'host': {'acceleration': 'KVM/VirtIO/VirGL', 'qemu_version': '10.2.1', 'guest_memory_mib': 6144,
             'graphics': read(a / 'host-gl.json'), 'virgl_module_sha256': read(a / 'live-verified.json')['module_sha256']},
    'comparison': {'run_order': ['pvclock', 'hpet', 'pvclock_per_vcpu'], 'guest_payloads_verified': len(ids_b), 'changed_payloads': changed,
                   'world_hashes_identical': True, 'normalized_qemu_inputs_equal': True, 'efi_binding': boots,
                   'graphics_sha256': ids_b['/system/mod/graphics.sys'], 'eligible': False},
    'build': build,
    'initial_prototype': {'scope': 'Bootstrap vCPU record paired with TSC reads on this test host',
                          'patch_sha256': hashes(root, ('kvm-clock.patch',))['kvm-clock.patch'],
                          'boot_clock_microbenchmark': {'reads_per_arm': reads, 'hpet_total_tsc_cycles': hpet_cycles,
                                                       'kvm_total_tsc_cycles': kvm_cycles,
                                                       'hpet_cycles_per_read': round(hpet_cycles / reads, 2),
                                                       'kvm_cycles_per_read': round(kvm_cycles / reads, 2)}},
    'per_vcpu_prototype': {
        'cpu_count': cpus,
        'hpet_anchor_uncertainty_ns': uncertainty,
        'kernel_sha256': ids_p[changed[0]],
        'patch_sha256': hashes(root, ('kvm-pvclock-per-vcpu.patch',))['kvm-pvclock-per-vcpu.patch'],
        'host_test': {
            'sanitizers': ['address', 'undefined'],
            'leak_sanitizer_enabled': False,
            'coverage': ['distinct TSC offsets', 'unsupported and incomplete startup', 'invalid page records',
                         'monotonic continuation on HPET'],
            'fixture_sha256': hashes(root, ('test_per_cpu_clock.py',))['test_per_cpu_clock.py'],
        },
    },
    'runs': {'hpet': summarize(b), 'pvclock': summarize(a), 'pvclock_per_vcpu': summarize(p)},
    'sodium': {'run': str(sodium.relative_to(project)), 'sodium': '0.5.8', 'fabric_loader': '0.15.11',
               'seconds': sm['duration_seconds'], 'fps': sm['f3_summary'], 'f3_readings': [x['fps'] for x in sm['samples']],
               'min_and_max_visible_sections': [min(sm['f3_summary']['chunks']), max(sm['f3_summary']['chunks'])],
               'samples_with_pending_chunk_work': 20, 'measurement_eligible': False,
               'termination': sr['status'], 'exit_check': 'The save and quit button was not verified before the timeout.',
               'record_sha256': hashes(sodium, ('prepared.json', 'measurement.json', 'result.json', 'controller-status.json'))},
    'virgl_thread_sync': {'run': str(thread.relative_to(project)), 'renderer_accepted_thread_flag': True,
                          'failure': 'Host libepoxy asserted because the GLX/EGL context was not current before desktop login.',
                          'gameplay_sample_collected': False,
                          'record_sha256': hashes(thread, ('qemu.log', 'controller-status.json', 'result.json'))},
    'virgl_fence_notify': {
        'scope': 'Same per-vCPU clock guest and launch, with a QEMU-only preload',
        'identical_guest_payloads': len(ids_p),
        'identical_efi_binding': True,
        'normalized_qemu_inputs_equal': True,
        'renderer': {'virglrenderer': '1.2.0-2ubuntu2', 'host_sdl_backend': 'X11 GLX'},
        'mechanism': 'Restore the SDL context after creating the shared fence context, guard contextless retirement, and use eventfd to request the existing QEMU fence handler',
        'probe': {
            'cleared_current_context_reproduces_libepoxy_assertion': True,
            'fences_retired_after_rebinding': 400,
            'log_sha256': hashes(probe_logs, ('poll.log', 'thread-restore.log',
                                              'thread-restore-clear.log', 'thread-restore-clear-rebind.log')),
        },
        'host_observation': notify_config,
        'source_sha256': hashes(probe_dir, ('probe.c', 'fence_notify.c')),
        'run': summarize(notify),
    },
    'lapic_timer': {
        'scope': 'Same per-vCPU clock workload with a 1000 Hz guest LAPIC tick',
        'comparison_control': str(p.relative_to(project)),
        'guest_payloads_verified': len(ids_timer),
        'changed_payloads': changed,
        'normalized_qemu_inputs_equal': True,
        'efi_binding': {'control': boots['pvclock_per_vcpu'], 'candidate': timer_boot},
        'build': timer_build,
        'calibration': timer_calibration,
        'run': summarize(timer),
    },
    'fast_two_chunks': {
        'scope': 'Vanilla Minecraft at the same position and resolution with Fast graphics and two-chunk view distance',
        'comparison_control': str(timer.relative_to(project)),
        'scene_overrides': {'render_distance': 2, 'visible_chunks': 34},
        'options': fast_options,
        'options_sha256': ids_fast[options_path],
        'guest_payloads_verified': len(ids_fast),
        'changed_payloads': [options_path],
        'identical_efi_binding': True,
        'normalized_qemu_inputs_equal': True,
        'calibration': fast_calibration,
        'run': summarize(fast, render_distance=2, visible_chunks=34),
    },
    'gameplay_120_fps_verified': False, 'hd520_hardware_verified': False,
}

output.write_text(json.dumps(report, indent=2) + '\n')
