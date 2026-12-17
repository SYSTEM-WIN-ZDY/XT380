#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Boot XJ380 on a PIIX IDE controller and verify real LBA48 writes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import time

from run_wsod_qemu import layout, update_kernel


ROOT = Path(__file__).resolve().parents[1]
PROBE_LBA = (1 << 28) + 123
PROBE_BYTES = 3 * 512
PROBE_OFFSET = PROBE_LBA * 512


def run(*arguments, **options):
    return subprocess.run([str(argument) for argument in arguments], check=True, **options)


def ninja_command(target):
    output = subprocess.check_output([str(ROOT / "ninja"), "-f", "build.ninja", "-t", "commands", target],
                                     cwd=ROOT, text=True)
    return shlex.split(output.strip().splitlines()[-1].rsplit(" && ", 1)[-1])


def build_kernel(work):
    log = work / "build.log"
    with log.open("w") as output:
        result = subprocess.run([str(ROOT / "ninja"), "-f", "build.ninja", "all", "-j4"],
                                cwd=ROOT, stdout=output, stderr=subprocess.STDOUT)
    if result.returncode:
        raise AssertionError("Kernel build failed; see " + str(log) + "\n" + log.read_text(errors="replace")[-8000:])


def compile_probe(work):
    command = ninja_command("out/special/main.o")
    command[command.index("-c") + 1] = str(ROOT / "tests/ide_qemu_kernel_probe.cpp")
    command[command.index("-o") + 1] = str(work / "probe.o")
    command[command.index("-MF") + 1] = str(work / "probe.d")
    run(*command, cwd=ROOT)
    command = ninja_command("out/kernel.krl")
    command[command.index("-o") + 1] = str(work / "kernel.krl")
    run(*command, "--wrap=_Z10mount_rootv", work / "probe.o", cwd=ROOT)


def expected_data():
    return bytes((index * 37 + 0x5b) & 0xff for index in range(PROBE_BYTES))


def boot(work, image, data_disk, qemu, firmware, timeout):
    serial = work / "serial.log"
    command = [str(qemu), "-machine", "q35", "-cpu", "max", "-m", "2048", "-smp", "4",
               "-bios", str(firmware), "-display", "none", "-monitor", "stdio", "-serial",
               "file:" + str(serial), "-no-reboot", "-no-shutdown", "-nic", "none",
               "-drive", f"if=none,id=system,format=raw,file={image},cache=writeback",
               "-device", "piix3-ide,id=legacy",
               "-device", "ide-hd,bus=legacy.0,unit=0,drive=system,bootindex=0",
               "-drive", f"if=none,id=data,format=raw,file={data_disk},cache=writeback",
               "-device", "ide-hd,bus=legacy.0,unit=1,drive=data"]
    (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    with (work / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output,
                                   cwd=ROOT, env={**os.environ, "TMPDIR": str(work)}, text=True)
        try:
            deadline = time.monotonic() + timeout
            entered = False
            while time.monotonic() < deadline and process.poll() is None:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                if not entered and "XJ380 Boot Manager" in content:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                if "IDE_QEMU" in content and "Creating User Process. Process Name: login" in content:
                    break
                if "Page fault virtual address (cr2)" in content:
                    raise AssertionError(content[-8000:])
                time.sleep(0.25)
            else:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                raise AssertionError("PIIX IDE QEMU boot/probe timed out\n" + content[-10000:])
        finally:
            if process.poll() is None:
                process.stdin.write("quit\n")
                process.stdin.flush()
                process.wait(timeout=15)
                assert process.returncode == 0, "QEMU exited with " + str(process.returncode)
        content = serial.read_text(errors="replace")
        assert "IDE_QEMU PASS" in content, content[-10000:]
        assert "IDE: PCI 0:0:2.0 class=10180" in content, "PIIX IDE controller was not discovered\n" + content[-10000:]
        assert "ide1 registered" in content, "same-channel slave disk was not registered\n" + content[-10000:]
        assert "Creating User Process. Process Name: login" in content, "normal login did not start\n" + content[-10000:]
        print("\n".join(line for line in content.splitlines() if line.startswith(("IDE:", "IDE_QEMU"))))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--qemu", type=Path, default=ROOT / "out/host-tools/qemu-10.2.4/qemu-system-x86_64")
    parser.add_argument("--firmware", type=Path, default=ROOT / "OVMF.fd")
    parser.add_argument("--timeout", type=float, default=180)
    parser.add_argument("--skip-build", action="store_true")
    args = parser.parse_args()
    source = args.image.resolve(strict=True)
    qemu = args.qemu.resolve(strict=True)
    firmware = args.firmware.resolve(strict=True)
    work = Path(tempfile.mkdtemp(prefix="xj380-ide-piix-qemu-"))
    print("PIIX IDE QEMU workspace:", work, flush=True)
    if not args.skip_build:
        build_kernel(work)
    compile_probe(work)
    image = work / "system.img"
    shutil.copyfile(source, image)
    update_kernel(image, work, work / "kernel.krl", modules=True)

    data_disk = work / "ide-slave.img"
    with data_disk.open("wb") as stream:
        stream.truncate(140 * 1024 * 1024 * 1024)
    boot(work, image, data_disk, qemu, firmware, args.timeout)

    with data_disk.open("rb") as stream:
        stream.seek(PROBE_OFFSET)
        actual = stream.read(PROBE_BYTES)
    expected = expected_data()
    assert actual == expected, "flushed PIIX IDE LBA48 bytes differ after QEMU shutdown"
    report = {
        "result": "PASS",
        "machine": "q35 with explicit PIIX3 IDE PCI controller",
        "controller_class": "0101",
        "channel": "primary",
        "unit": "slave",
        "lba": PROBE_LBA,
        "byte_offset": PROBE_OFFSET,
        "sectors": PROBE_BYTES // 512,
        "sha256": hashlib.sha256(actual).hexdigest(),
        "login_reached": True,
        "workspace": str(work),
    }
    (work / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print("PIIX IDE read/write/flush and host readback passed:", json.dumps(report, sort_keys=True), flush=True)


if __name__ == "__main__":
    main()
