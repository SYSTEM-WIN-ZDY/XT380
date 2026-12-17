# SPDX-License-Identifier: Apache-2.0
"""Compile the entire production IDE driver against a scripted hardware boundary."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def headers(work):
    for name in ('device.h', 'proto.hpp', 'pci/pci.h', 'block_source.h', 'fs/vfs/vfs.h',
                 'ioctl.h', 'wsod_storage.h', 'mutex.h', 'task/scheduler.h', 'task/termination.h'):
        path = work / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#pragma once\n#include "ide_host_stubs.h"\n')
    (work / 'ide_host_stubs.h').write_bytes((ROOT / 'tests/ide_host_stubs.h').read_bytes())
    (work / 'ide').mkdir(exist_ok=True)
    (work / 'ide/ide.h').write_bytes((ROOT / 'OpenXJ380/include/ide/ide.h').read_bytes())
    (work / 'ide_production.inc').write_text(
        '#include "' + str(ROOT / 'OpenXJ380/driver/ide/ide.cpp') + '"\n')
