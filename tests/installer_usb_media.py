# SPDX-License-Identifier: Apache-2.0
"""Create a disposable GPT/FAT32 image by extracting the actual supplied ISO.

This exercises ISO-mode file-copy semantics, not the Rufus application UI.
Only new regular image files and owned temporary children are ever written.
"""
from pathlib import Path
import subprocess
import tempfile


def make_fat32_usb(iso, output, size_mib):
    iso, output = Path(iso), Path(output)
    if output.exists() or output.is_symlink() or size_mib < 128:
        raise ValueError('a new disposable image of at least 128 MiB is required')

    def run(*args):
        subprocess.run(list(map(str, args)), check=True, capture_output=True)

    with output.open('xb') as stream:
        stream.truncate(size_mib * 1048576)
    last_sector = (size_mib - 1) * 2048 - 1
    run('sgdisk', '--clear', f'--new=1:2048:{last_sector}', '--typecode=1:ef00',
        '--change-name=1:XJ380 Installer', output)
    run('mkfs.vfat', '-F', '32', '-h', '2048', '--offset=2048', output, (size_mib - 2) * 1024)
    with tempfile.TemporaryDirectory(prefix='iso-copy-', dir=output.parent) as temporary:
        tree = Path(temporary) / 'files'
        run('xorriso', '-osirrox', 'on', '-indev', iso, '-extract', '/', tree)
        run('mcopy', '-s', '-i', str(output) + '@@1048576', *sorted(tree.iterdir()), '::/')
