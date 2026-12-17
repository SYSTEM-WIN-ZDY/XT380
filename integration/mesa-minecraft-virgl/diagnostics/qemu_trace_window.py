#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Gate VirGL handler tracing to the measurement on an owned QEMU."""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import socket
import stat
import struct
import time


LIFECYCLE_EVENTS = ('virtio_gpu_cmd_ctx_create', 'virtio_gpu_cmd_ctx_destroy')
WINDOW_EVENTS = (
    'virtio_gpu_cmd_ctx_submit', 'virtio_gpu_cmd_ctx_res_attach', 'virtio_gpu_cmd_ctx_res_detach',
    'virtio_gpu_cmd_set_scanout', 'virtio_gpu_cmd_res_flush', 'virtio_gpu_fence_ctrl', 'virtio_gpu_fence_resp',
)
LOG_NAME = 'minecraft-scanout.trace'


def arguments(control, work, available):
    endpoint = control / 'trace.sock'
    output = work / LOG_NAME
    if output.exists() or output.is_symlink() or not set(LIFECYCLE_EVENTS + WINDOW_EVENTS) <= set(available):
        raise ValueError('Missing QEMU trace events or trace would overwrite an existing file')
    return ['-qmp', f'unix:{endpoint},server=on,wait=off', '-msg', 'timestamp=on',
            '-d', ','.join(f'trace:{event}' for event in LIFECYCLE_EVENTS), '-D', str(output)]


class Qmp:
    def __init__(self, channel):
        self.channel = channel
        self.pending = b''
        self.sequence = 0

    def read(self, deadline):
        while b'\n' not in self.pending:
            self.channel.settimeout(max(.001, deadline - time.monotonic()))
            block = self.channel.recv(16384)
            if not block or time.monotonic() > deadline:
                raise RuntimeError('Owned QEMU did not respond to trace control')
            self.pending += block
            if len(self.pending) > 262144:
                raise ValueError('Oversized QMP trace reply')
        message, self.pending = self.pending.split(b'\n', 1)
        return json.loads(message)

    def execute(self, command, **arguments):
        self.sequence += 1
        request = {'id': self.sequence, 'execute': command, 'arguments': arguments}
        self.channel.sendall(json.dumps(request).encode('ascii') + b'\n')
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            reply = self.read(deadline)
            if 'event' in reply:
                continue
            if reply.get('id') != self.sequence or 'return' not in reply:
                raise RuntimeError(f'QMP {command} failed: {reply}')
            return reply['return']
        raise RuntimeError(f'QMP {command} timed out')

    def trace_state(self):
        rows = self.execute('trace-event-get-state', name='virtio_gpu_*')
        return {row['name']: row['state'] for row in rows}

    def require_state(self, state):
        all_events = self.trace_state()
        if any(all_events.get(event) != state for event in WINDOW_EVENTS):
            raise RuntimeError(f'QEMU did not report all sampling events {state}')

    def set_trace(self, active):
        for event in WINDOW_EVENTS:
            self.execute('trace-event-set-state', name=event, enable=active)
        self.require_state('enabled' if active else 'disabled')


@contextmanager
def connect(endpoint, pid, alive):
    endpoint = Path(endpoint)
    parent = endpoint.parent.lstat()
    if (not alive() or pid <= 0 or endpoint.name != 'trace.sock' or not stat.S_ISDIR(parent.st_mode) or
            parent.st_uid != os.getuid() or stat.S_IMODE(parent.st_mode) != 0o700):
        raise ValueError('Trace control requires a private directory and a live owned QEMU')
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as channel:
        channel.settimeout(3)
        channel.connect(str(endpoint))
        credentials = channel.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize('3i'))
        peer_pid, peer_uid, _ = struct.unpack('3i', credentials)
        if peer_pid != pid or peer_uid != os.getuid() or not alive():
            raise ValueError('The QMP socket does not belong to the recorded QEMU')
        qmp = Qmp(channel)
        if 'QMP' not in qmp.read(time.monotonic() + 3):
            raise RuntimeError('Missing QMP trace greeting')
        qmp.execute('qmp_capabilities')
        yield qmp


def stamp():
    return {'host_ns': time.time_ns(), 'monotonic_ns': time.monotonic_ns()}


@contextmanager
def trace_window(endpoint, pid, alive):
    """Yield mutable metadata; preserve gameplay/shutdown if diagnostics fail."""
    evidence = {'qemu_pid': pid, 'events': WINDOW_EVENTS, 'enable_started': stamp()}
    touched = False
    try:
        with connect(endpoint, pid, alive) as qmp:
            qmp.require_state('disabled')
            touched = True
            qmp.set_trace(True)
        evidence['enabled'] = stamp()
    except (OSError, RuntimeError, ValueError) as error:
        evidence['enable_error'] = str(error)
    try:
        yield evidence
    finally:
        if touched:
            evidence['disable_started'] = stamp()
            try:
                with connect(endpoint, pid, alive) as qmp:
                    qmp.set_trace(False)
                evidence['disabled'] = stamp()
            except (OSError, RuntimeError, ValueError) as error:
                evidence['disable_error'] = str(error)
