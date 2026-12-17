# SPDX-License-Identifier: Apache-2.0
"""Explicit acceleration for owned local test guests; no host permission changes."""
import os


def cpu_arguments(accel='tcg', tb_size_mib=None):
    if accel not in ('tcg', 'kvm'):
        raise ValueError('unsupported test accelerator')
    if tb_size_mib is not None and (accel != 'tcg' or not 16 <= tb_size_mib <= 2048):
        raise ValueError('translation-cache size applies only to TCG, 16..2048 MiB')
    if accel == 'kvm':
        # Fail before preparing an image; never silently substitute TCG or
        # change the device ACL, account groups, or sudo configuration.
        descriptor = os.open('/dev/kvm', os.O_RDWR | os.O_CLOEXEC)
        os.close(descriptor)
        return ['-cpu', 'host', '-accel', 'kvm']
    return ['-cpu', 'max', *(['-accel', 'tcg,tb-size=' + str(tb_size_mib)]
                            if tb_size_mib is not None else [])]
