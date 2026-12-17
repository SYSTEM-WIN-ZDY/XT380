# SPDX-License-Identifier: Apache-2.0
"""Validate the pinned product module used for the sheet fence diagnostic."""

from hashlib import sha256
import json
from pathlib import Path
import re


GRAPHICS = '/system/mod/graphics.sys'
PROBE_ENV = 'XJ380_MINECRAFT_SHEET_FENCES'
PIN = Path(__file__).resolve().parents[1] / 'evidence/xsk21-virgl-sheet-fence-probe-20261205.json'
STARTUP = re.compile(r'^graphics timing: [^\r\n]* boot_id=([0-9a-f]{32}) '
                     r'module_build_id=([0-9a-f]{40})\r?$', re.M)


def module_for(case):
    pin = json.loads(PIN.read_text())['diagnostic_module']
    path = case / 'perf/sheet-fence-observation/graphics.sys'
    data = path.read_bytes()
    if (not data.startswith(b'\x7fELF\x02\x01') or b'SHEET_DEVICE_FRAME seq=' not in data or
            sha256(data).hexdigest() != pin['sha256']):
        raise ValueError('The sheet fence diagnostic module does not match the pin')
    return path, pin


def require_same_boot(serial, guest_log, pin):
    headers = STARTUP.findall(serial)
    if len(headers) != 1 or headers[0][1] != pin['build_id']:
        raise ValueError('The guest did not report one startup with the pinned sheet fence module')
    with guest_log.open(encoding='ascii', errors='replace') as log:
        header = STARTUP.fullmatch(log.readline(1024).rstrip('\r\n'))
    if not header or header.groups() != headers[0]:
        raise ValueError('The graphics log does not match the observed boot and module')
