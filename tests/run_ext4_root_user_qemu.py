# SPDX-License-Identifier: Apache-2.0
"""Run ordinary account/home syscall checks on disposable bound ext4 roots."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

from run_native_ext4_qemu import ROOT, ninja_command, run
from run_bound_root_qemu import ROOT_TYPE, clone, copy_range, gpt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stage", type=Path, required=True)
    arguments = parser.parse_args()
    work = Path(tempfile.mkdtemp(prefix="xj380-root-user-qemu-"))
    print("Root user-syscall workspace:", work, flush=True)
    for target, source, name in (("out/special/main.o", "ext4_root_user_kernel_probe.cpp", "kernel-probe"),
                                 ("out/login/login.o", "ext4_root_user_probe.cpp", "user")):
        command = ninja_command(target)
        command[command.index("-c") + 1] = str(ROOT / "tests" / source)
        command[command.index("-o") + 1] = str(work / (name + ".o"))
        command[command.index("-MF") + 1] = str(work / (name + ".d"))
        run(*command, cwd=ROOT)
    kernel = ninja_command("out/kernel.krl")
    kernel[kernel.index("-o") + 1] = str(work / "kernel.krl")
    run(*kernel, "--wrap=_Z10mount_rootv", "--wrap=_Z16vfs_check_accessP8vfs_nodePKci",
        "--wrap=_Z24vfs_check_child_creationP8vfs_nodePKc", "--wrap=_Z21permissions_file_moveP8vfs_nodePKc",
        work / "kernel-probe.o", cwd=ROOT)
    user = ninja_command("out/login.elf")
    user[user.index("-o") + 1] = str(work / "user.elf")
    user[user.index("out/login/login.o")] = str(work / "user.o")
    run(*user, cwd=ROOT)
    stage = work / "root"
    run("cp", "-a", "--reflink=auto", "--", arguments.stage, stage)
    run("cp", "--", work / "kernel.krl", stage / "system/kernel.krl")
    run("cp", "--", work / "user.elf", stage / "apps/system/login/login.elf")
    notices = stage / "system/licenses/native-ext4"
    for name in ("SOURCE.json", "PROVENANCE.md"):
        run("cp", "--", ROOT / "OpenXJ380/driver/fs/ext4" / name, notices / name)
    spec = importlib.util.spec_from_file_location("image_builder", ROOT / "OpenXJ380/tools/make_disk_image.py")
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    base = work / "base.img"
    builder.build_image(stage, base, filesystem="ext4", size_mib=512, esp_mib=64)
    results = []
    for bus in ("ahci", "nvme"):
        case = work / bus
        case.mkdir()
        disk = case / "system.img"
        clone(base, disk)
        serial = case / "serial.log"
        command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "2048", "-smp", "4",
                   "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
                   "-serial", "file:" + str(serial), "-nic", "none",
                   "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback"]
        if bus == "ahci":
            command += ["-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
        else:
            command += ["-device", "nvme,drive=system,serial=XJ380-ROOT-USER,bootindex=0"]
        (case / "command.json").write_text(json.dumps(command, indent=2))
        with (case / "qemu.log").open("w") as output:
            process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                       cwd=ROOT, env=dict(os.environ, TMPDIR=str(case)))
            started = time.monotonic()
            entered = False
            try:
                while process.poll() is None and time.monotonic() - started < 240:
                    content = serial.read_text(errors="replace") if serial.exists() else ""
                    assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                    assert "EXT4_ROOT_USER FAIL" not in content, content[-12000:]
                    assert "EXT4_ROOT_USER_KERNEL FAIL" not in content, content[-12000:]
                    if not entered and time.monotonic() - started > 8:
                        process.stdin.write("sendkey ret\n")
                        process.stdin.flush()
                        entered = True
                    time.sleep(0.1)
                assert process.poll() == 0, "user syscall boot did not power off cleanly: " + str(serial)
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=5)
        content = serial.read_text(errors="replace")
        assert "Mount bound ext4 root OK" in content
        assert "EXT4_ROOT_USER DONE PASS failures=0" in content, content[-12000:]
        assert "EXT4_ROOT_USER_KERNEL PASS completion" in content, content[-12000:]
        assert "EXT4: power cleanup complete (0)" in content, content[-12000:]
        _, partitions = gpt(disk)
        root = next(partition for partition in partitions if partition["type"] == ROOT_TYPE)
        partition = case / "root.img"
        copy_range(disk, partition, root["offset"], root["size"])
        run("e2fsck", "-fn", partition, stdout=subprocess.DEVNULL)
        final = run("debugfs", "-R", "cat /users/rootprobe/renamed.txt", partition, capture_output=True)
        assert final.stdout == b"new-data"
        for name in ("/users/rootprobe/lifecycle.tmp", "/users/rootprobe/source.txt",
                     "/users/rootprobe/replacement.txt", "/users/rootprobe-moved",
                     "/users/rootprobe/ime/forbidden.txt"):
            absent = run("debugfs", "-R", "stat " + name, partition, capture_output=True)
            assert b"File not found" in absent.stderr, (bus, name, absent.stdout)
        with partition.open("rb") as stream:
            stream.seek(1024)
            superblock = stream.read(1024)
        assert not int.from_bytes(superblock[0x60:0x64], "little") & 4
        assert not int.from_bytes(superblock[0xe8:0xec], "little")
        results.append({"bus": bus, "user_passes": content.count("EXT4_ROOT_USER PASS"), "failures": 0,
                        "ordinary_home_rename": True, "protected_targets_refused": True,
                        "guest_poweroff_returncode": 0, "linux_data_and_fsck": True, "serial": str(serial)})
        print(bus, "ordinary home rename/overwrite/FD lifetime, private protections and clean poweroff PASS", flush=True)
    (work / "results.json").write_text(json.dumps({"result": "PASS", "results": results}, indent=2) + "\n")


if __name__ == "__main__":
    main()
