# SPDX-License-Identifier: Apache-2.0
"""Verify ordinary ext4 VFS mutations on real AHCI/NVMe QEMU devices."""
import os
import re
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from run_native_ext4_qemu import ROOT, build_kernel, ninja_command, run


def power_cut(work, command, boot, disk, compile_command, link_command):
    compile_cut = list(compile_command)
    compile_cut[compile_cut.index("-c") + 1] = str(ROOT / "tests/ext4_powercut_kernel_probe.cpp")
    compile_cut[compile_cut.index("-o") + 1] = str(work / "cut.o")
    compile_cut[compile_cut.index("-MF") + 1] = str(work / "cut.d")
    run(*compile_cut, cwd=ROOT)
    link_cut = list(link_command)
    link_cut[link_cut.index("-o") + 1] = str(work / "cut.krl")
    run(*link_cut, "--wrap=_Z10mount_rootv", "--wrap=_Z9vfs_writeP8vfs_nodePvmm",
        "--wrap=_Z9vfs_ioctlP8vfs_nodemPv", work / "cut.o", cwd=ROOT)
    run("mcopy", "-o", "-i", str(boot) + "@@1048576", work / "cut.krl", "::/system/kernel.krl")
    serial = work / "powercut-serial.log"
    launch = list(command)
    launch[launch.index("-serial") + 1] = "file:" + str(serial)
    with (work / "powercut-qemu.log").open("w") as output:
        process = subprocess.Popen(launch, stdin=subprocess.PIPE, stdout=output, stderr=output,
                                   cwd=ROOT, env=dict(os.environ, TMPDIR=str(work)), text=True)
        try:
            deadline = time.monotonic() + 120
            entered = False
            while time.monotonic() < deadline and process.poll() is None:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                assert "Page fault virtual address (cr2)" not in content, content[-8000:]
                assert "EXT4_POWERCUT FAIL" not in content, content[-8000:]
                if "EXT4_POWERCUT COMMIT_DURABLE_BEFORE_CHECKPOINT" in content:
                    break
                if not entered and time.monotonic() > deadline - 110:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                time.sleep(0.1)
            else:
                raise AssertionError("No durable commit observed before power cut: " + str(serial))
        finally:
            process.kill()
            process.wait(timeout=5)
    # Replay an independent copy with Linux; leave the actual disk untouched
    # for the native mount/recovery on the next QEMU boot.
    copied = work / "linux-powercut-replay.img"
    with disk.open("rb") as source, copied.open("wb") as output:
        source.seek(1024 * 1024)
        output.write(source.read(126 * 1024 * 1024))
    absent = run("debugfs", "-R", "stat /power-created", copied, capture_output=True)
    assert b"File not found" in absent.stderr, absent.stdout
    replay = subprocess.run(["e2fsck", "-fy", str(copied)], capture_output=True)
    assert replay.returncode in (0, 1), replay.stdout + replay.stderr
    run("e2fsck", "-fn", copied, stdout=subprocess.DEVNULL)
    information = run("debugfs", "-R", "stat /power-created", copied, capture_output=True).stdout
    assert b"Mode:  0600" in information and b"User:   123" in information, information
    print("QEMU SIGKILL after durable commit: home name absent; Linux independently replayed metadata.", flush=True)
    run("mcopy", "-o", "-i", str(boot) + "@@1048576", work / "kernel.krl", "::/system/kernel.krl")


def install_user_probe(work, boot):
    compile_user = ninja_command("out/login/login.o")
    compile_user[compile_user.index("-c") + 1] = str(ROOT / "tests/ext4_vfs_user_probe.cpp")
    compile_user[compile_user.index("-o") + 1] = str(work / "user.o")
    compile_user[compile_user.index("-MF") + 1] = str(work / "user.d")
    run(*compile_user, cwd=ROOT)
    link_user = ninja_command("out/login.elf")
    link_user[link_user.index("-o") + 1] = str(work / "user.elf")
    link_user[link_user.index("out/login/login.o")] = str(work / "user.o")
    run(*link_user, cwd=ROOT)
    run("mcopy", "-o", "-i", str(boot) + "@@1048576", work / "user.elf", "::/apps/system/login/login.elf")


def main():
    work = Path(tempfile.mkdtemp(prefix="xj380-ext4-vfs-qemu-"))
    print("Ext4 VFS QEMU fixture:", work, flush=True)
    build_kernel(work)
    compile_command = ninja_command("out/special/main.o")
    compile_command[compile_command.index("-c") + 1] = str(ROOT / "tests/ext4_vfs_kernel_probe.cpp")
    compile_command[compile_command.index("-o") + 1] = str(work / "probe.o")
    compile_command[compile_command.index("-MF") + 1] = str(work / "probe.d")
    run(*compile_command, "-DXJ380_EXT4_EXPECT_RECOVERY", cwd=ROOT)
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
    (files / "sym").symlink_to("target")
    # Force a genuine htree root so ordinary kernel/user mutations, including
    # open-unlink and replacement, exercise indexed directories on both buses.
    for number in range(500):
        (files / ("indexed-fixture-%04d" % number)).touch()
    partition = work / "partition.img"
    with partition.open("wb") as stream:
        stream.truncate(126 * 1024 * 1024)
    run("mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-O", "^orphan_file",
        "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", files, partition)
    indexed = subprocess.run(["e2fsck", "-fyD", str(partition)], capture_output=True)
    assert indexed.returncode in (0, 1), indexed.stdout + indexed.stderr
    root_inode = run("debugfs", "-R", "stat /", partition, capture_output=True).stdout
    root_flags = re.search(rb"Flags:\s*(0x[0-9a-fA-F]+)", root_inode)
    assert root_flags and int(root_flags.group(1), 16) & 0x1000, root_inode
    disks = [work / "ahci.img", work / "nvme.img"]
    partition_end = 2048 + partition.stat().st_size // 512 - 1
    for disk in disks:
        if disk == disks[1]:
            # Exercise checksummed commits through a real NVMe controller too.
            # debugfs remains an independent fixture generator, never linked.
            commands = work / "journal-v3.txt"
            commands.write_text("journal_open -c -v 3\njournal_close\n")
            run("debugfs", "-w", "-f", commands, partition, stdout=subprocess.DEVNULL)
            run("e2fsck", "-fn", partition, stdout=subprocess.DEVNULL)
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
    power_cut(work, command, boot, disks[0], compile_command, link_command)
    # Only the second boot runs the ordinary user ELF. The power-cut prelude
    # above retains its independent kernel and untouched native-recovery disk.
    install_user_probe(work, boot)
    with (work / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output,
                                   cwd=ROOT, env=dict(os.environ, TMPDIR=str(work)), text=True)
        try:
            deadline = time.monotonic() + 180
            entered = False
            while time.monotonic() < deadline and process.poll() is None:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                assert "EXT4_CLEAN_UNMOUNT FAIL" not in content, content[-12000:]
                if not entered and time.monotonic() > deadline - 170:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                if "EXT4_VFS DONE" in content:
                    assert "EXT4_VFS DONE PASS" in content, content[-8000:]
                    if "EXT4_USER DONE" in content:
                        assert "EXT4_USER DONE PASS" in content, content[-12000:]
                        if "EXT4_CLEAN_UNMOUNT PASS" in content:
                            break
                time.sleep(0.25)
            else:
                raise AssertionError("QEMU VFS/user syscall probe timed out; see " + str(serial))
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
    content = serial.read_text(errors="replace")
    owner = re.search(r"EXT4_USER META uid=(\d+) gid=(\d+)", content)
    assert owner, "User syscall probe did not report its created inode identity"
    user_expected = bytearray(12288)
    user_expected[:5] = b"user-"
    user_expected[4099:4099 + len(b"after-tail-zero")] = b"after-tail-zero"
    expected = bytearray(20000)
    payload = b"vfs-write-after-truncate"
    expected[37:37 + len(payload)] = payload
    for disk in disks:
        check = work / (disk.stem + "-partition.img")
        with disk.open("rb") as source, check.open("wb") as output:
            source.seek(1024 * 1024)
            shutil.copyfileobj(source, output, length=1024 * 1024)
        with check.open("r+b") as stream:
            stream.truncate(126 * 1024 * 1024)
        run("e2fsck", "-fn", check, stdout=subprocess.DEVNULL)
        with check.open("rb") as stream:
            stream.seek(1024)
            superblock = stream.read(1024)
        assert not int.from_bytes(superblock[0x60:0x64], "little") & 4, "RECOVER remains after clean unmount"
        assert int.from_bytes(superblock[0xe8:0xec], "little") == 0, "An orphan remains after final close"
        result = subprocess.run(["debugfs", "-R", "cat /target", str(check)], check=True, capture_output=True)
        assert result.stdout == original, disk
        result = subprocess.run(["debugfs", "-R", "cat /alias", str(check)], check=True, capture_output=True)
        assert result.stdout == original, disk
        result = subprocess.run(["debugfs", "-R", "cat /replaced", str(check)], check=True, capture_output=True)
        assert result.stdout == expected, disk
        information = subprocess.run(["debugfs", "-R", "stat /replaced", str(check)], check=True,
                                     capture_output=True, text=True).stdout
        assert "Mode:  0600" in information and "User:   123" in information and "Group:   456" in information, information
        for name in ("/remove", "/dir/new", "/unsupported", "/sym", "/renamed-sym"):
            absent = subprocess.run(["debugfs", "-R", "stat " + name, str(check)], check=True, capture_output=True)
            assert b"File not found" in absent.stderr, (disk, name, absent.stdout, absent.stderr)
        if disk == disks[0]:
            for name, payload in (("/user-final", user_expected), ("/user-at-final", b"renameat-user"),
                                  ("/user-finished", b"PASS\n")):
                result = subprocess.run(["debugfs", "-R", "cat " + name, str(check)], check=True, capture_output=True)
                assert result.stdout == payload, (name, len(result.stdout))
                information = run("debugfs", "-R", "stat " + name, check, capture_output=True).stdout.decode()
                identity = re.search(r"User:\s*(\d+)\s+Group:\s*(\d+)", information)
                assert "Mode:  0600" in information and identity and identity.groups() == owner.groups(), information
            for name in ("/user-main", "/user-at-source", "/user-remove", "/user-missing",
                         "/user-held-source", "/user-held-target", "/user-child-orphan"):
                absent = run("debugfs", "-R", "stat " + name, check, capture_output=True)
                assert b"File not found" in absent.stderr, (name, absent.stdout, absent.stderr)
            attribute = work / "persisted-xattr.bin"
            run("debugfs", "-R", "ea_get -f " + str(attribute) + " /user-final user.persist", check,
                stdout=subprocess.DEVNULL)
            assert attribute.read_bytes() == bytes((0, 0x7f, 0x80, 0xff, ord('x')))
            information = run("debugfs", "-R", "stat /user-final", check, capture_output=True).stdout
            assert b"ffffffff:ee6b27fc" in information and b"80000000:1d6f3455" in information, information
            print("User SYS writes/renameat/truncate: Linux metadata and exact data readback passed.")
        print(disk.name, "Linux fsck, metadata and exact VFS data readback passed.")
    for line in serial.read_text(errors="replace").splitlines():
        if line.startswith(("EXT4_VFS", "EXT4_USER", "EXT4_CLEAN_UNMOUNT")) or "EXT4_USER " in line:
            print(line)


if __name__ == "__main__":
    main()
