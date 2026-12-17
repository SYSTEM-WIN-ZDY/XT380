# SPDX-License-Identifier: Apache-2.0
"""Verify real AHCI/NVMe flush and bounded native ext4 journaled overwrites."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from run_native_ext4_qemu import ROOT, build_kernel, ninja_command, run


def main():
    work = Path(tempfile.mkdtemp(prefix="xj380-storage-write-qemu-"))
    print("Storage QEMU fixture:", work, flush=True)
    build_kernel(work)
    compile_command = ninja_command("out/special/main.o")
    compile_command[compile_command.index("-c") + 1] = str(ROOT / "tests/storage_flush_kernel_probe.cpp")
    compile_command[compile_command.index("-o") + 1] = str(work / "probe.o")
    compile_command[compile_command.index("-MF") + 1] = str(work / "probe.d")
    run(*compile_command, cwd=ROOT)
    link_command = ninja_command("out/kernel.krl")
    link_command[link_command.index("-o") + 1] = str(work / "kernel.krl")
    run(*link_command, "--wrap=_Z10mount_rootv", work / "probe.o", cwd=ROOT)
    boot = work / "boot.img"
    run("cp", "--sparse=always", ROOT / "XJ380.img", boot)
    run("mcopy", "-o", "-i", str(boot) + "@@1048576", work / "kernel.krl", "::/system/kernel.krl")
    files = work / "root"
    files.mkdir()
    original = bytes((i * 79 + 7) % 256 for i in range(12000))
    (files / "target").write_bytes(original)
    (files / "alias").hardlink_to(files / "target")
    partition = work / "partition.img"
    with partition.open("wb") as stream:
        stream.truncate(126 * 1024 * 1024)
    run("mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-O", "^orphan_file",
        "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", files, partition)
    disks = [work / "ahci.img", work / "nvme.img"]
    partition_end = 2048 + partition.stat().st_size // 512 - 1
    for disk in disks:
        with disk.open("wb") as stream:
            stream.truncate(128 * 1024 * 1024)
        run("sgdisk", "--clear", f"--new=1:2048:{partition_end}", "--typecode=1:8300", disk,
            stdout=subprocess.DEVNULL)
        with disk.open("r+b") as output, partition.open("rb") as source:
            output.seek(1024 * 1024)
            shutil.copyfileobj(source, output)
    serial = work / "serial.log"
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "4096", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio",
               "-serial", "file:" + str(serial), "-no-reboot", "-no-shutdown",
               "-drive", f"if=none,id=boot,format=raw,file={boot}", "-device", "ahci,id=ahci",
               "-device", "ide-hd,bus=ahci.0,drive=boot,bootindex=0",
               "-drive", f"if=none,id=ahcidata,format=raw,file={disks[0]},cache=writeback",
               "-device", "ide-hd,bus=ahci.1,drive=ahcidata",
               "-drive", f"if=none,id=nvmedata,format=raw,file={disks[1]},cache=writeback",
               "-device", "nvme,drive=nvmedata,serial=XJ380-DATA",
               "-netdev", "user,id=net0", "-device", "e1000,netdev=net0",
               "-audiodev", "driver=none,id=snd0", "-device", "ich9-intel-hda",
               "-device", "hda-output,audiodev=snd0"]
    with (work / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output,
                                   cwd=ROOT, env=dict(os.environ, TMPDIR=str(work)), text=True)
        try:
            deadline = time.monotonic() + 120
            entered = False
            while time.monotonic() < deadline and process.poll() is None:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                assert "Page fault virtual address (cr2)" not in content, content[-8000:]
                if not entered and time.monotonic() > deadline - 110:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                if "STORAGE_WRITE DONE" in content:
                    assert "STORAGE_WRITE DONE PASS" in content, content[-8000:]
                    if "Creating User Process. Process Name: login" in content:
                        break
                time.sleep(0.25)
            else:
                raise AssertionError("QEMU write probe/login timed out; see " + str(serial))
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
    expected = bytearray(original)
    expected[17:37] = b"native-journal-write"
    expected[37:55] = b"kernel-cache-write"
    for disk in disks:
        check = work / (disk.stem + "-partition.img")
        with disk.open("rb") as source, check.open("wb") as output:
            source.seek(1024 * 1024)
            shutil.copyfileobj(source, output, length=1024 * 1024)
        with check.open("r+b") as stream:
            stream.truncate(126 * 1024 * 1024)
        run("e2fsck", "-fn", check, stdout=subprocess.DEVNULL)
        result = subprocess.run(["debugfs", "-R", "cat /target", str(check)], check=True, capture_output=True)
        assert result.stdout == expected, disk
        result = subprocess.run(["debugfs", "-R", "cat /alias", str(check)], check=True, capture_output=True)
        assert result.stdout == expected, disk
        print(disk.name, "Linux fsck and exact data readback passed.")
    for line in serial.read_text(errors="replace").splitlines():
        if line.startswith("STORAGE_WRITE"):
            print(line)


if __name__ == "__main__":
    main()
