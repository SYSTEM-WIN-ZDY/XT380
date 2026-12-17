#!/usr/bin/env python3
"""Verify collision-safe recovery and preservation of a corrupt pending commit."""
import argparse
import json
from pathlib import Path
import struct
import tempfile

from run_wsod_qemu import ROOT, boot, checksum, extract_file, run, update_kernel


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True, help='owned or production FAT image; only clones are changed')
    args = parser.parse_args()
    source = args.image.resolve(strict=True)
    before = (source.stat().st_size, source.stat().st_mtime_ns)
    work = Path(tempfile.mkdtemp(prefix='xj380-wsod-recovery-qemu-'))
    print('WSOD recovery QEMU workspace:', work, flush=True)
    image = work / 'system.img'
    run('cp', '--reflink=auto', '--sparse=always', source, image)
    update_kernel(image, work, ROOT / 'out/kernel.krl', modules=True)
    stamp = '20260101000000'
    payload = b'XJ380 WSOD recovery fixture\nerror=RECOVERY_TEST\n[end report]\n'
    envelope = struct.pack('<16sIII15s469x', b'XJ380-WSOD-v1', 1, len(payload), checksum(payload), stamp.encode())
    data = envelope + payload + bytes(256 * 1024 - len(payload))
    pending = work / 'pending.bin'
    pending.write_bytes(data)
    old = work / 'old.bdl'
    old.write_bytes(b'previous report must remain byte-identical\n')
    volume = str(image) + '@@1048576'
    run('mcopy', '-o', '-i', volume, pending, '::/system/wsod/.pending')
    run('mcopy', '-o', '-i', volume, old, f'::/system/wsod/SB{stamp}.bdl')
    serial = boot(image, work / 'collision', 120, False)
    assert f'SB{stamp}-001.bdl' in serial
    extract_file(image, f'/system/wsod/SB{stamp}-001.bdl', work / 'recovered.bdl')
    extract_file(image, f'/system/wsod/SB{stamp}.bdl', work / 'old-after.bdl')
    assert (work / 'recovered.bdl').read_bytes() == payload
    assert (work / 'old-after.bdl').read_bytes() == old.read_bytes()
    damaged = bytearray(data)
    damaged[512] ^= 1
    pending.write_bytes(damaged)
    run('mcopy', '-o', '-i', volume, pending, '::/system/wsod/.pending')
    serial = boot(image, work / 'corrupt', 120, False, recovery_error=True)
    assert 'WSOD recovered:' not in serial and 'WSOD storage armed:' not in serial
    extract_file(image, '/system/wsod/.pending', work / 'corrupt-after.bin')
    assert (work / 'corrupt-after.bin').read_bytes() == damaged
    assert before == (source.stat().st_size, source.stat().st_mtime_ns)
    result = {'result': 'PASS', 'collision_preserves_old_report': True, 'corrupt_pending_preserved': True,
              'corrupt_pending_disables_capture': True, 'source_image_unchanged': True, 'work': str(work)}
    (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result), flush=True)


if __name__ == '__main__': main()
