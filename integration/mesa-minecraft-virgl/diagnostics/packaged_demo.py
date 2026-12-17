#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""First boot and gameplay checks for the packaged Minecraft Demo."""
import hashlib
import json
import math
import re
import struct
import subprocess
import time
import uuid

ENTRY = '/apps/minecraft-demo17.desktop'
USER = 'guiapp'
HOME = f'/users/{USER}'
SAVE = f'{HOME}/.local/share/minecraft/1.20.4/saves/Demo_World'
REGISTRY = '/system/config/usereg.dat'
WIDTH, HEIGHT = 1280, 768
FILES_WIDTH, FILES_HEIGHT = 800, 450
LIST_TOP, ROW_HEIGHT = 144, 24
VISIBLE_ROWS = (FILES_HEIGHT - LIST_TOP - 8) // ROW_HEIGHT
ASCII_LOWER = str.maketrans('ABCDEFGHIJKLMNOPQRSTUVWXYZ', 'abcdefghijklmnopqrstuvwxyz')
LAUNCH = re.compile(
    r'(?m)^\[busybox-debug\] do_xapi_RunArgs fpath=/apps/system/linux-gui/linux-gui\.elf\s*\n'
    r'\[busybox-debug\] do_xapi_RunArgs argv\[0\]=/apps/system/linux-gui/linux-gui\.elf\s*\n'
    r'\[busybox-debug\] do_xapi_RunArgs argv\[1\]=--desktop-file\s*\n'
    rf'\[busybox-debug\] do_xapi_RunArgs argv\[2\]={HOME}\s*\n'
    rf'\[busybox-debug\] do_xapi_RunArgs argv\[3\]={re.escape(ENTRY)}\s*$'
)


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def debugfs(partition, command):
    return subprocess.run(['debugfs', '-R', command, partition], capture_output=True, check=True)


def entries(partition, directory):
    result = debugfs(partition, f'ls -p {directory}')
    rows = {}
    for line in result.stdout.splitlines():
        if not line:
            continue
        fields = line.decode().split('/')
        require(len(fields) == 8 and not fields[0] and not fields[-1], f'Invalid ext4 listing: {directory}')
        _, inode, mode, _, _, name, _, _ = fields
        if int(inode) and name not in ('.', '..'):
            require(name not in rows, f'Duplicate directory entry: {directory}/{name}')
            rows[name] = int(mode, 8)
    if not rows and b'/./' not in result.stdout:
        raise RuntimeError(f'Cannot verify ext4 directory {directory}: {result.stderr.decode().strip()}')
    return rows


def unseeded_demo_entry(partition):
    require(not entries(partition, '/users'), 'The image already has user state')
    config = entries(partition, '/system/config')
    require(not any(name == 'usereg.dat' or name.startswith('usereg.dat.') for name in config),
            'The image already has an account registry')
    require('minecraft-acceptance' not in entries(partition, '/'), 'The image contains a guest test launcher')
    apps = entries(partition, '/apps')
    basename = ENTRY.rsplit('/', 1)[1]
    require(apps.get(basename, 0) & 0o170000 == 0o100000, 'The packaged Demo entry is absent')
    # File Manager puts directories first, then compares ASCII names ignoring case.
    require(len(apps) <= 255, 'The packaged Apps directory exceeds the File Manager entry limit')
    require(all(mode & 0o170000 in (0o040000, 0o100000) for mode in apps.values()),
            'The packaged Apps directory contains an unexpected entry type')
    order = sorted(apps, key=lambda name: (apps[name] & 0o170000 != 0o040000, name.translate(ASCII_LOWER), name))
    return {'demo_row': order.index(basename), 'apps_entry_count': len(order)}


def pixel(frame, x, y):
    offset = 3 * (y * frame[0] + x)
    return frame[2][offset:offset + 3]


def first_account_form(frame):
    return (frame[:2] == (WIDTH, HEIGHT) and
            all(min(pixel(frame, x, y)) >= 248 for x in (350, 480) for y in (150, 200, 250)) and
            pixel(frame, 350, 313) == b'\x00\xa2\xe8')


def file_manager(frame, location):
    if frame[:2] != (WIDTH, HEIGHT):
        return None
    # Find the separator above the directory rows, then verify the toolbar
    # and the selected sidebar item before mapping a click into the client.
    separator = b'\xc4' * (3 * FILES_WIDTH)
    span = WIDTH * 3
    found = []
    for y in range(143, HEIGHT - 234):
        x = frame[2].find(separator, y * span, (y + 1) * span)
        if x < 0 or (x - y * span) % 3:
            continue
        x = (x - y * span) // 3
        top = y - LIST_TOP + 1
        if (top + FILES_HEIGHT <= HEIGHT and pixel(frame, x + 24, top + 19) == b'\xea' * 3 and
                pixel(frame, x + 100, top + 12) == b'\xff' * 3 and
                pixel(frame, x + 112, top + 156 + location * 34) == b'\xe5\xf3\xff'):
            found.append((x, top))
    return found[0] if len(found) == 1 else None


def demo_visible_row(trial, frame, location):
    row, total = (trial.prepared[name] for name in ('demo_row', 'apps_entry_count'))
    x, y = location
    if row < VISIBLE_ROWS:
        return frame, location, row, 0
    # The initial view starts at entry zero. The scrollbar's bottom click
    # scrolls to the maximum base; verify the thumb before clicking a file.
    click_x, bar_end = FILES_WIDTH - 14, FILES_HEIGHT - 11
    # Read the thumb a few pixels left of the click, away from the cursor.
    sample_x = x + FILES_WIDTH - 20
    thumb, track = b'\xa4' * 3, b'\xf2' * 3
    require(pixel(frame, sample_x, y + LIST_TOP + 1) == thumb and
            pixel(frame, sample_x, y + bar_end - 1) == track,
            'The Apps scrollbar does not start at the expected top position')
    trial.click_at(x + click_x, y + bar_end - 2)

    def at_end(shot):
        bounds = file_manager(shot, 2)
        if bounds == location and pixel(shot, sample_x, y + bar_end - 1) == thumb:
            return bounds
        return None

    frame, location = trial.wait_image('Apps scrolled to the bottom', at_end, 30)
    base = total - VISIBLE_ROWS
    require(0 <= row - base < VISIBLE_ROWS, 'The packaged Demo entry is outside the verified viewport')
    return frame, location, row - base, base


def direct_launch(serial):
    return len(LAUNCH.findall(serial)) == 1


def accessibility_continue(font, frame):
    """Find the Continue button on the pinned client's first-launch screen."""
    from ui_labels import find_label

    width, height, pixels, _window = frame
    if (width, height) != (WIDTH, HEIGHT):
        return None
    # At GUI scale 2 the welcome text is centered in the client. Search
    # its observed positions for both packaged widths and require Continue
    # at the matching offset to distinguish the welcome screen from the Demo prompt.
    for client_width, welcome_x in ((854, 320), (640, 214)):
        welcome = find_label(font, width, height, pixels, 'Welcome to Minecraft!',
                             (welcome_x, 192, WIDTH - client_width + welcome_x + 1, HEIGHT - 480 + 193))
        if welcome is not None:
            x, y = welcome['x'] + 64, welcome['y'] + 244
            button = find_label(font, width, height, pixels, 'Continue', (x, y, x + 1, y + 1))
            if button is not None:
                return button
    return None


def power_menu_matches(frame, reference):
    """Match all three stock menu labels over a translucent background."""
    width, height, pixels, _window = frame
    if (width, height) != (WIDTH, HEIGHT) or reference[:2] != (WIDTH, HEIGHT):
        return False

    def dark_pixels(image, y_start):
        # Ignore the background of the menu. Anti-aliased glyph edges
        # become lighter or darker with the window underneath.
        dark = set()
        for y in range(y_start, y_start + 15):
            for x in range(247, 279):
                offset = (y * WIDTH + x) * 3
                if max(image[offset:offset + 3]) <= 65:
                    dark.add((x, y))
        return dark

    for top in (32, 54, 76):
        expected = dark_pixels(reference[2], top)
        actual = dark_pixels(pixels, top)
        if len(expected) < 30 or 4 * len(expected & actual) < 3 * len(expected | actual):
            return False
    return True


def from_file_manager(trial):
    trial.wait_serial('production login', lambda s: 'Process Name: login' in s, 180)
    frame, _ = trial.wait_image('first administrator account form', first_account_form, 120)
    trial.lower_own_window(frame)
    trial.stage('FIRST_ACCOUNT_FORM', capture=trial.save('first-account-form', frame))
    password = 'demo3840'  # Account exists only on this disposable guest.
    keys = [*USER, 'tab', *password, 'tab', *password, 'ret']
    trial.commands([f'sendkey {key} 40' for key in keys])
    trial.wait_serial('first-account desktop and Dock', lambda s:
                      'Process login exit' in s and 'Process Name: desktop' in s and
                      'Process Name: dock' in s, 180)
    wait_for_dock(trial)
    trial.click_at(287, 12)  # First Dock item at 1280 px: Files.
    trial.wait_serial('File Manager started by Dock', lambda s: 'Process Name: fmanager' in s, 75)
    _, (x, y) = trial.wait_image('File Manager with Root selected', lambda f: file_manager(f, 0), 75)
    trial.click_at(x + 65, y + 230)
    frame, location = trial.wait_image('File Manager with Apps selected', lambda f: file_manager(f, 2), 75)
    frame, (x, y), visible, base = demo_visible_row(trial, frame, location)
    row_y = y + LIST_TOP + visible * ROW_HEIGHT
    require(any(min(pixel(frame, col, line)) < 100
                for col in range(x + 160, x + 344) for line in range(row_y + 4, row_y + 20)),
            'The Demo file row was not painted')
    trial.stage('PACKAGED_APPS_DIRECTORY', path='/apps', scroll_base=base, capture=trial.save('packaged-apps', frame))
    trial.click_at(x + 220, row_y + 12, count=2)
    trial.stage('SHORTCUT_DOUBLE_CLICK', path=ENTRY, row=trial.prepared['demo_row'])
    trial.wait_serial('the shipped .desktop through Linux GUI', direct_launch, 120)
    trial.stage('PACKAGED_ENTRYPOINT_CONFIRMED', path=ENTRY)


def wait_for_dock(trial):
    reference = trial.work.parent / 'shutdown-menu-reference.png'
    from control_ab import png_rgb

    w, h, expected = png_rgb(reference)
    require((w, h) == (WIDTH, HEIGHT), 'Unexpected Dock reference dimensions')

    def label(pixels):
        return b''.join(pixels[3 * (w * y + 275):3 * (w * y + 304)] for y in range(3, 21))

    frame, _ = trial.wait_image('the native Dock Files label',
                                lambda f: label(f[2]) == label(expected), 60)
    trial.stage('ORDINARY_LOGIN', account=USER, capture=trial.save('fresh-desktop', frame))


def angle_delta(before, after):
    return [(after[0] - before[0] + 180) % 360 - 180, after[1] - before[1]]


def stationary_jump(before, after):
    x, y, z = before['coords']
    next_x, next_y, next_z = after['coords']
    return next_y - y > .15 and math.hypot(next_x - x, next_z - z) < .02


def jump_observed(checks):
    if 'jump' not in checks:
        return checks['movement']['coords'][1] > checks['spawn']['coords'][1]
    jump = checks['jump']
    return bool(jump and stationary_jump(jump['before'], jump['in_air']))


def play_fresh_world(trial):
    from control_ab import TITLE, write_json

    def pose(frame):
        state = trial.f3(frame)
        if state['header'] == TITLE and state['coords'] is not None and state['camera'] is not None:
            return {key: state[key] for key in ('coords', 'camera')}
        return None

    frame, before = trial.wait_image('live F3 in the new Demo world', pose, 90)
    trial.stage('FRESH_WORLD_ENTERED', pose=before, capture=trial.save('fresh-world', frame))

    # A directional move can end downhill even when a jump succeeded. Sample
    # a space-only input before moving and keep the observed takeoff pose.
    jump = None
    for _ in range(3):
        trial.input('sendkey spc 200')
        until = time.monotonic() + 1.2
        while trial.alive() and time.monotonic() < until:
            frame = trial.frame()
            airborne = pose(frame) if frame else None
            if airborne and stationary_jump(before, airborne):
                jump = {'before': before, 'in_air': airborne, 'capture': trial.save('fresh-jump', frame)}
                break
            time.sleep(.05)
        if jump:
            break
    if jump:
        trial.wait_image('landing at the original position', lambda f: pose(f) == before, 20)

    def moved_from_spawn(frame):
        state = pose(frame)
        if state and math.hypot(*(state['coords'][i] - before['coords'][i] for i in (0, 2))) > .5:
            return state
        return None

    trial.input('sendkey w-spc 1400')
    try:
        frame, moved = trial.wait_image('movement from the fresh spawn', moved_from_spawn, 25)
    except RuntimeError:
        # A newly spawned player may start against a block.
        trial.input('sendkey d-spc 1400')
        frame, moved = trial.wait_image('sideways movement from the fresh spawn', moved_from_spawn, 40)
    move_capture = trial.save('fresh-movement', frame)
    # Vanilla can consume the first delta when activating the grab.
    trial.input('mouse_move 1 0')
    _, start = trial.wait_image('camera away from the pitch limit',
                                lambda f: (state := pose(f)) and abs(state['camera'][1]) < 80 and state, 30)

    def look(previous, counts, sign, name):
        trial.input(f'mouse_move {counts[0]} {counts[1]}')

        def verify(frame):
            current = pose(frame)
            if current is None:
                return None
            delta = angle_delta(previous['camera'], current['camera'])
            if all(sign * value > 1 for value in delta):
                return {'pose': current, 'counts': counts, 'delta': delta}
            return None

        frame, result = trial.wait_image(name, verify, 40)
        return result | {'capture': trial.save(name, frame)}

    forward = look(start, [32, 24], 1, 'fresh-mouse-forward')
    reverse = look(forward['pose'], [-32, -24], -1, 'fresh-mouse-reverse')
    # A jump may still be landing in the first frame after the mouse motion.
    last = None

    def settled(frame):
        nonlocal last
        current = pose(frame)
        same = current is not None and current == last
        last = current
        return current if same else None

    _, final = trial.wait_image('stable pose before saving', settled, 55)
    write_json(trial.work / 'playability.json', {
        'spawn': before, 'movement': moved, 'movement_capture': move_capture,
        'jump': jump,
        'camera_start': start, 'camera': forward, 'camera_reverse': reverse, 'before_save': final,
    })
    trial.quit_from_world()


def audit(work, partition):
    from control_ab import java_exit_observed
    from minecraft_scene_preflight import read_nbt

    result = json.loads((work / 'result.json').read_text())
    prepared = json.loads((work / 'prepared.json').read_text())
    require(prepared['unseeded'] and result['scope'] == 'fresh-packaged-demo',
            'No unseeded packaged Demo for this audit')
    events = [json.loads(line) for line in (work / 'controller-events.jsonl').read_text().splitlines()]
    phases = ('FIRST_ACCOUNT_FORM', 'ORDINARY_LOGIN', 'PACKAGED_APPS_DIRECTORY', 'SHORTCUT_DOUBLE_CLICK',
              'PACKAGED_ENTRYPOINT_CONFIRMED', 'FIRST_ACCESSIBILITY_CONTINUED', 'ORDINARY_TITLE', 'FRESH_WORLD_ENTERED',
              'SAVE_RETURNED_TO_TITLE', 'QUIT_SENT', 'NATIVE_SHUTDOWN')
    selected = [event for event in events if event['phase'] in phases]
    require([event['phase'] for event in selected] == list(phases) and selected[3]['path'] == ENTRY,
            'The fresh-install GUI lifecycle is incomplete')
    require([row['kind'] for row in events if row['phase'] == 'CLICK'] == ['play', 'continue', 'save', 'quit'],
            'The ordinary Demo menu sequence is incomplete')
    require(result['guest_poweroff'] and result['qemu_exit'] == result['readonly_fsck'] == 0 and
            not result['forced'] and not result['runner_error'], 'Guest-initiated shutdown or read-only fsck failed')
    require(result['display_backend'] == 'wayland' and result['display_virgl'] and
            result['client_normal_exit'] and result['texture_atlas_reported'] and
            not result['crash_reported'] and not result['initialization_error'], 'Native client lifecycle failed')
    serial = (work / 'serial.log').read_text(errors='replace')
    app = (work / 'desktop-client.log').read_text(errors='replace')
    require(direct_launch(serial) and java_exit_observed(serial) and
            'ThreadedAnvilChunkStorage: All dimensions are saved' in app,
            'The installed launcher, Java exit, or game save was not confirmed')
    width, height = prepared.get('window_pixels', (854, 480))
    require(all(type(value) is int and 240 <= value <= 8192 for value in (width, height)),
            'Invalid packaged client window size')
    ready = re.findall(r'(?m)^(?:\[xapi-serial task=wayland [^\n]*?\] )?WAYLAND_GPU_FRAME '
                       rf'surface=(\d+) size={width}x{height} cpu_snapshot=0\b', serial)
    rows = [tuple(map(int, row)) for row in re.findall(
        r'(?m)^(?:\[xapi-serial task=wayland [^\n]*?\] )?WAYLAND_WINDOW_FRAMES '
        r'surface=(\d+) frames=(\d+) gpu=(\d+) cpu=(\d+) capture_reads=(\d+)', serial)]
    require(len(rows) == 1 and str(rows[0][0]) in ready and rows[0][1] == rows[0][2] > 0 and rows[0][3:] == (0, 0),
            'The native Demo window did not present every frame on the GPU')
    require(set(entries(partition, '/users')) == {USER} and debugfs(partition, f'cat {REGISTRY}').stdout,
            'First-user account did not persist')
    level = read_nbt((work / 'saved-level.dat').read_bytes())['Data']
    require(level['Version']['Name'] == '1.20.4', 'Unexpected saved Minecraft version')
    # level.dat can still name an older pose; use it to identify the player file.
    player_id = uuid.UUID(bytes=struct.pack('>4i', *level['Player']['UUID']))
    player_data = debugfs(partition, f'cat {SAVE}/playerdata/{player_id}.dat').stdout
    player = read_nbt(player_data)
    checks = json.loads((work / 'playability.json').read_text())
    require(player['UUID'] == level['Player']['UUID'] and
            math.dist(checks['spawn']['coords'], checks['movement']['coords']) > .5 and
            all(delta > 1 for delta in checks['camera']['delta']) and
            all(delta < -1 for delta in checks['camera_reverse']['delta']),
            'Movement or two-way mouse direction was not observed')
    final = checks['before_save']
    require(math.dist(final['coords'], player['Pos']) < .005 and
            math.hypot(*angle_delta(final['camera'], player['Rotation'])) < .06,
            'Stopped player data does not match the final on-screen pose')
    return {
        'scope': 'fresh-packaged-demo', 'entrypoint': ENTRY, 'first_account': USER,
        'image_before_boot': prepared['image_sha256'], 'image_after_shutdown': result['final_image_sha256'],
        'wayland_window': dict(zip(('surface', 'frames', 'gpu', 'cpu', 'capture_reads'), rows[0])),
        'spawn': checks['spawn'], 'position_saved': player['Pos'], 'orientation_saved': player['Rotation'],
        'mouse_delta_forward': checks['camera']['delta'], 'mouse_delta_reverse': checks['camera_reverse']['delta'],
        'guest_poweroff': True, 'readonly_fsck': 0, 'fps_sample': False,
        'audio_device': 'OSS Default' if 'OpenAL initialized on device OSS Default' in app else None,
        'saved_player_sha256': hashlib.sha256(player_data).hexdigest(),
    }
