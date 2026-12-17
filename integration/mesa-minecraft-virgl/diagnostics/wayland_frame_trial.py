# SPDX-License-Identifier: Apache-2.0
"""Payload and readback helpers for the opt-in native Minecraft diagnostic."""

from pathlib import Path
import re


WAYLAND = '/apps/system/wayland/wayland.elf'
LIBRARY = '/usr/share/minecraft-client/1.20.4/xj380-virgl-timing.so'
EGL_VENDOR = '/usr/lib/libEGL_mesa.so.0'
GAME = '/users/guiapp/.local/share/minecraft/1.20.4'
SUBMIT = 'virgl-submit.bin'
CLIENT = 'mesa-wayland-client.bin'
RENDER = 'mesa-render-thread.bin'
CLIENT_MAGIC = b'XJ3MWCL1'


def launcher_with_trace(launcher, *, client_timing=False):
    mark = b'exec /usr/bin/java17 '
    if launcher.count(mark) != 1:
        raise ValueError('Expected a single exec of Java in the sealed launcher')
    exports = f'export XJ380_VIRGL_SUBMIT_TIMELINE={GAME}/{SUBMIT}\n'
    if client_timing:
        exports += (f'export XJ380_MESA_CLIENT_TIMELINE={GAME}/{CLIENT}\n'
                    f'export XJ380_RENDER_THREAD_TIMELINE={GAME}/{RENDER}\n')
    exports += f'export LD_PRELOAD="{LIBRARY}${{LD_PRELOAD:+ $LD_PRELOAD}}"\n\n'
    return launcher.replace(mark, exports.encode('ascii') + mark)


def validate_payloads(wayland, library, egl=None):
    wayland = Path(wayland)
    payload = wayland.read_bytes() if wayland.is_file() else b''
    if b'WAYLAND_FRAME_TIMING_SAVED' not in payload:
        raise ValueError(f'Missing or incorrect diagnostic binary: {wayland}')
    library = Path(library)
    submit = library.read_bytes() if library.is_file() else b''
    if b'XJ3VSUB2' not in submit:
        raise ValueError(f'Missing or incorrect diagnostic binary: {library}')
    sync_timing = b'WAYLAND_SYNC_TIMING_SAVED' in payload
    if egl is not None:
        vendor = Path(egl).read_bytes()
        if (not sync_timing or b'XJ3WLSY2' not in payload or CLIENT_MAGIC not in submit or b'XJ3VREN2' not in submit or
                b'xj380_mesa_wayland_note\0' not in vendor or b'libEGL_mesa.so.0\0' not in vendor):
            raise ValueError('Client timing requires the serial-aware Wayland, client interposer and Mesa EGL probes')
    return sync_timing


def require_fresh(listing):
    if any(name in (SUBMIT, CLIENT, RENDER) or re.fullmatch(r'wayland-(frame|sync)-\d+\.bin', name)
           for name in names(listing)):
        raise ValueError('The donor image already contains a Wayland or Mesa trace')


def names(listing):
    # debugfs ls -p emits inode/mode/uid/gid/name/size fields separated by '/'.
    return [line.split(b'/')[5].decode('ascii', errors='replace')
            for line in listing.splitlines() if line.startswith(b'/') and line.count(b'/') >= 6]


def read_traces(read, work, *, sync_timing=False, client_timing=False):
    listing = names(read('ls -p ' + GAME))
    ledgers = [name for name in listing if re.fullmatch(r'wayland-frame-\d+\.bin', name)]
    if len(ledgers) != 1:
        raise ValueError('Expected one Wayland frame ledger on the stopped guest disk')
    traces = [(ledgers[0], b'XJ3WLFR1', 25, 32768 * 64 + 24), (SUBMIT, b'XJ3VSUB2', 25, 65536 * 40 + 24)]
    sync = [name for name in listing if re.fullmatch(r'wayland-sync-\d+\.bin', name)]
    expected_sync = [ledgers[0].replace('wayland-frame-', 'wayland-sync-')] if sync_timing else []
    if sync != expected_sync:
        raise ValueError('Unexpected or missing Wayland sync ledger on the stopped guest disk')
    if sync:
        # A run with no display sync requests can still have a valid empty ledger.
        traces.append((sync[0], (b'XJ3WLSY1', b'XJ3WLSY2'), 24, 32768 * 48 + 24))
    present = {name for name in listing if name in (CLIENT, RENDER)}
    if present != ({CLIENT, RENDER} if client_timing else set()):
        raise ValueError('Unexpected or missing Mesa client ledger on the stopped guest disk')
    if client_timing:
        traces.extend(((CLIENT, CLIENT_MAGIC, 25, 131072 * 32 + 24),
                       (RENDER, b'XJ3VREN2', 25, 65536 * 72 + 24)))
    if client_timing and (not sync or not sync[0].endswith('.bin')):
        raise ValueError('Mesa client trace requires the Wayland display sync ledger')
    for name, magic, minimum, limit in traces:
        content = read('cat ' + GAME + '/' + name)
        if not content.startswith(magic) or not minimum <= len(content) <= limit:
            raise ValueError(f'Missing or invalid guest trace: {name}')
        with (work / name).open('xb') as stream:
            stream.write(content)
