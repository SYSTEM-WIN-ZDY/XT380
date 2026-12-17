"""Verify every vCPU leaves AP startup with caching enabled, using a temporary FAT image.

Use --accel kvm under the same device permissions as normal project QEMU runs.
The original image, boot settings and running sessions are not modified.
"""
import argparse
import json
import os
from pathlib import Path
import re
import select
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, default=ROOT / 'XJ380.img')
    parser.add_argument('--kernel', type=Path, default=ROOT / 'out/kernel.krl')
    parser.add_argument('--accel', choices=('tcg', 'kvm'), default='tcg')
    parser.add_argument('--memory-mib', type=int, default=1024)
    parser.add_argument('--timeout', type=float, default=90)
    args = parser.parse_args()
    if args.accel == 'kvm' and not os.access('/dev/kvm', os.R_OK | os.W_OK):
        parser.error('KVM device access is required; run with your normal QEMU/KVM permissions.')
    image = args.image.resolve(strict=True)
    original = image.stat()
    work = Path(tempfile.mkdtemp(prefix='xj380-cpu-cache-qemu-'))
    print('CPU cache QEMU workspace:', work, flush=True)
    subprocess.run(['cp', '--reflink=auto', '--sparse=always', '--', str(image), str(work / 'system.img')], check=True)
    volume = str(work / 'system.img') + '@@1048576'
    staged = [(args.kernel.resolve(strict=True), '::/system/kernel.krl')]
    staged += [(p, '::/system/mod/' + p.name) for p in sorted((ROOT / 'out').glob('*.sys'))]
    for source, destination in staged:
        subprocess.run(['mcopy', '-o', '-i', volume, str(source), destination], check=True)
    serial = work / 'serial.log'
    command = ['qemu-system-x86_64', '-machine', 'q35', '-accel', args.accel,
               '-cpu', 'host' if args.accel == 'kvm' else 'max', '-m', str(args.memory_mib), '-smp', '4',
               '-bios', str(ROOT / 'OVMF.fd'), '-display', 'none', '-monitor', 'stdio', '-no-reboot',
               '-serial', 'file:' + str(serial), '-nic', 'user,model=e1000',
               '-drive', f'if=none,id=system,format=raw,file={work}/system.img,cache=writeback',
               '-device', 'ahci,id=ahci', '-device', 'ide-hd,bus=ahci.0,drive=system,bootindex=0']
    (work / 'command.json').write_text(json.dumps(command, indent=2) + '\n')
    with (work / 'qemu.log').open('wb') as errors:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors,
                                   cwd=ROOT, env={**os.environ, 'TMPDIR': str(work)}, bufsize=0)
        buffered = b''

        def prompt():
            nonlocal buffered
            deadline = time.monotonic() + 10
            while b'(qemu)' not in buffered:
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not select.select([process.stdout], [], [], remaining)[0]:
                    raise AssertionError('QEMU monitor timeout: ' + str(work))
                data = os.read(process.stdout.fileno(), 65536)
                if not data:
                    raise AssertionError('QEMU monitor closed: ' + errors.name)
                buffered += data
            answer, buffered = buffered.split(b'(qemu)', 1)
            return answer.decode(errors='replace')

        def monitor(text):
            process.stdin.write((text + '\n').encode())
            process.stdin.flush()
            answer = prompt()
            with (work / 'monitor.log').open('a') as output:
                output.write(answer)
            return answer

        result = {'result': 'FAIL', 'accel': args.accel, 'work': str(work)}
        try:
            prompt()
            kvm = monitor('info kvm')
            if args.accel == 'kvm':
                assert 'enabled' in kvm, kvm
            deadline = time.monotonic() + args.timeout
            entered = False
            while time.monotonic() < deadline:
                assert process.poll() is None, errors.name
                content = serial.read_text(errors='replace') if serial.exists() else ''
                for fault in ('Page fault virtual address', 'Fatal AP cache initialization', 'PANIC'):
                    assert fault not in content, content[-6000:]
                if 'XJ380 Boot Manager' in content and not entered:
                    monitor('sendkey ret')
                    entered = True
                if 'Creating User Process. Process Name: login' in content:
                    break
                time.sleep(.1)
            else:
                raise AssertionError('Boot did not reach application startup: ' + str(serial))
            # Read hardware state after all APs are online and ordinary work has
            # begun. TCG does not model the cache latency; these bits are still
            # an architectural invariant that must hold in either accelerator.
            monitor('stop')
            registers = monitor('info registers -a')
            monitor('cont')
            (work / 'registers.txt').write_text(registers)
            states = [{'cpu': int(cpu), 'cr0': '0x' + value.lower()}
                      for cpu, value in re.findall(r'CPU#(\d+).*?\bCR0=([0-9a-fA-F]+)', registers, re.S)]
            result['cpus'] = states
            assert len(states) == 4 and {s['cpu'] for s in states} == set(range(4)), states
            for state in states:
                assert int(state['cr0'], 16) & (3 << 29) == 0, ('CPU cache disabled', state)
            result.update({'result': 'PASS', 'all_cpu_caches_enabled': True, 'serial': str(serial)})
        finally:
            if process.poll() is None:
                process.stdin.write(b'quit\n')
                process.stdin.flush()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
            result['qemu_returncode'] = process.returncode
            result['source_image_unchanged'] = (image.stat().st_size, image.stat().st_mtime_ns) == (
                original.st_size, original.st_mtime_ns)
            (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        assert process.returncode == 0 and result['source_image_unchanged'], result
    print(json.dumps(result, indent=2), flush=True)


if __name__ == '__main__':
    main()
