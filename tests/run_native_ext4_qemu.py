# SPDX-License-Identifier: Apache-2.0
"""Boot a disposable test kernel and verify read-only ext4 VFS behavior."""
import hashlib
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]


def run(*arguments, **options):
    return subprocess.run([str(arg) for arg in arguments], check=True, **options)


def ninja_command(target):
    output = subprocess.check_output([str(ROOT / "ninja"), "-f", "build.ninja", "-t", "commands", target],
                                     cwd=ROOT, text=True)
    return shlex.split(output.strip().splitlines()[-1].rsplit(" && ", 1)[-1])


def build_kernel(work):
    log = work / "build.log"
    with log.open("w") as output:
        result = subprocess.run([str(ROOT / "ninja"), "-f", "build.ninja", "all", "-j8"],
                                cwd=ROOT, stdout=output, stderr=subprocess.STDOUT)
    if result.returncode:
        raise AssertionError("Kernel build failed; see " + str(log) + "\n" + log.read_text(errors="replace")[-8000:])


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while chunk := stream.read(1024 * 1024):
            digest.update(chunk)
    return digest.digest()


def main():
    work = Path(tempfile.mkdtemp(prefix="xj380-native-ext4-qemu-"))
    print("QEMU fixture:", work, flush=True)
    build_kernel(work)
    compile_command = ninja_command("out/special/main.o")
    compile_command[compile_command.index("-c") + 1] = str(ROOT / "tests/native_ext4_kernel_probe.cpp")
    compile_command[compile_command.index("-o") + 1] = str(work / "probe.o")
    compile_command[compile_command.index("-MF") + 1] = str(work / "probe.d")
    run(*compile_command, cwd=ROOT)
    link_command = ninja_command("out/kernel.krl")
    link_command[link_command.index("-o") + 1] = str(work / "kernel.krl")
    link_command += ["--wrap=_Z10mount_rootv", str(work / "probe.o")]
    run(*link_command, cwd=ROOT)
    boot = work / "boot.img"
    run("cp", "--sparse=always", ROOT / "XJ380.img", boot)
    run("mcopy", "-o", "-i", str(boot) + "@@1048576", work / "kernel.krl", "::/system/kernel.krl")
    files = work / "files"
    (files / "nested").mkdir(parents=True)
    (files / "nested/readme").write_bytes(b"native ext4 fixture\n")
    (files / "link").symlink_to("nested/readme")
    partition = work / "partition.img"
    with partition.open("wb") as stream:
        stream.truncate(126 * 1024 * 1024)
    run("mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-O", "^orphan_file",
        "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", files, partition)
    bad_partition = work / "bad-partition.img"
    run("cp", "--sparse=always", partition, bad_partition)
    run("debugfs", "-w", "-R", "symlink /broken " + "target/" * 30, bad_partition,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    blocks = subprocess.check_output(["debugfs", "-R", "blocks /broken", str(bad_partition)],
                                     stderr=subprocess.DEVNULL, text=True)
    with bad_partition.open("r+b") as stream:
        stream.seek(int(blocks.split()[0]) * 4096)
        stream.write(b"\0")
    disk = work / "data.img"
    with disk.open("wb") as stream:
        stream.truncate(384 * 1024 * 1024)
    run("sgdisk", "--clear", "--new=1:2048:260095", "--typecode=1:8300",
        "--new=2:260096:518143", "--typecode=2:8300",
        "--new=3:518144:-2048", "--typecode=3:8300", disk,
        stdout=subprocess.DEVNULL)
    with disk.open("r+b") as output, partition.open("rb") as source:
        output.seek(1024 * 1024)
        shutil.copyfileobj(source, output)
        output.seek(127 * 1024 * 1024)
        source.seek(0)
        shutil.copyfileobj(source, output)
        output.seek(253 * 1024 * 1024)
        with bad_partition.open("rb") as bad:
            shutil.copyfileobj(bad, output)
    before = sha(disk)
    serial = work / "serial.log"
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "4096", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio",
               "-serial", "file:" + str(serial), "-no-reboot", "-no-shutdown",
               "-drive", f"if=none,id=boot,format=raw,file={boot}", "-device", "ahci,id=ahci",
               "-device", "ide-hd,bus=ahci.0,drive=boot,bootindex=0",
               "-drive", f"if=none,id=data,format=raw,file={disk}",
               "-device", "ide-hd,bus=ahci.1,drive=data", "-netdev", "user,id=net0",
               "-device", "e1000,netdev=net0", "-audiodev", "driver=none,id=snd0",
               "-device", "ich9-intel-hda", "-device", "hda-output,audiodev=snd0"]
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
                if "NATIVE_EXT4 DONE" in content:
                    assert "NATIVE_EXT4 DONE PASS" in content, content[-8000:]
                    # Also keep booting the normal FAT32 system through login.
                    if "Creating User Process. Process Name: login" in content:
                        break
                time.sleep(0.25)
            else:
                raise AssertionError("QEMU probe/login timed out; inspect " + str(serial))
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
    assert sha(disk) == before, "read-only driver changed data disk bytes"
    run("e2fsck", "-fn", partition, stdout=subprocess.DEVNULL)
    for line in serial.read_text(errors="replace").splitlines():
        if line.startswith("NATIVE_EXT4"):
            print(line)
    print("Data image unchanged; normal FAT32 system reached login.")


if __name__ == "__main__":
    main()
