#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check Wi-Fi profile persistence and recovery on ext4 and bound FAT32 USB."""
import argparse
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import time
import zlib

from run_bound_root_qemu import ROOT_TYPE, copy_range, gpt
from run_native_ext4_qemu import ROOT, ninja_command, run


def build_test_kernel(work):
    command = ninja_command("out/special/main.o")
    command[command.index("-c") + 1] = str(ROOT / "tests/wifi_profile_kernel_probe.cpp")
    command[command.index("-o") + 1] = str(work / "probe.o")
    command[command.index("-MF") + 1] = str(work / "probe.d")
    run(*command, cwd=ROOT)
    command = ninja_command("out/kernel.krl")
    command[command.index("-o") + 1] = str(work / "kernel.krl")
    run(*command, "--wrap=_Z10mount_rootv", work / "probe.o", cwd=ROOT)


def make_disk(work, source, filesystem):
    stage = work / (filesystem + "-stage")
    run("cp", "-a", "--reflink=auto", "--", source, stage)
    shutil.copyfile(work / "kernel.krl", stage / "system/kernel.krl")
    profiles = stage / "config/network"
    if profiles.exists():
        # Both backends must create the missing directory on first save.
        profiles.rmdir()
    disk = work / (filesystem + ".img")
    if filesystem == "fat32":
        run("python3", ROOT / "tools/make_usb_image.py", "--root", stage, "--image", disk, "--spare-mib", "32")
    else:
        run("python3", ROOT / "OpenXJ380/tools/make_disk_image.py", "--root", stage, "--image", disk, "--fs", filesystem)
    shutil.rmtree(stage)
    return disk


def boot(work, disk, phase):
    fat = phase.startswith("fat32-")
    serial = work / (phase + ".log")
    command = [
        "qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
        "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
        "-serial", "file:" + str(serial), "-nic", "none",
        "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback",
    ]
    if fat:
        command += ["-device", "qemu-xhci,id=xhci", "-device", "usb-storage,bus=xhci.0,drive=system,bootindex=0"]
    else:
        command += ["-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    with (work / (phase + "-qemu.log")).open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output,
                                   text=True, cwd=ROOT)
        start = time.monotonic()
        entered = False
        try:
            while process.poll() is None and time.monotonic() - start < 90:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                assert "WIFI_PROFILE_PROBE FAIL" not in content and "Page fault virtual address (cr2)" not in content, serial
                if not entered and time.monotonic() - start > 8:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                time.sleep(0.15)
            assert process.poll() == 0, serial
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    content = serial.read_text(errors="replace")
    assert f"WIFI_PROFILE_PROBE PASS phase={phase} result=0" in content, serial
    if fat:
        assert "Mount bound FAT32 root OK" in content, serial
    else:
        assert "Mount bound ext4 root OK" in content, serial
        assert "EXT4: power cleanup failed" not in content, serial
    print(f"{phase}: PASS ({serial})", flush=True)


def verify_ext4(work, disk, saved):
    _, partitions = gpt(disk)
    root = next(entry for entry in partitions if entry["type"] == ROOT_TYPE)
    partition = work / "root.img"
    copy_range(disk, partition, root["offset"], root["size"])
    with partition.open("rb") as stream:
        stream.seek(1024 + 0x60)
        assert not int.from_bytes(stream.read(4), "little") & 4, "unexpected journal recovery flag"
    run("e2fsck", "-fn", partition, stdout=subprocess.DEVNULL)
    info = run("debugfs", "-R", "stat /config/network/wifi.conf", partition, capture_output=True, text=True)
    contents = run("debugfs", "-R", "ls -p /config/network", partition, capture_output=True, text=True)
    assert ".wifi-profile-" not in contents.stdout
    if saved:
        assert "Mode:  0600" in info.stdout and "Type: regular" in info.stdout
    else:
        assert "File not found" in info.stderr
    partition.unlink()


def read_fat_slot(volume, slot, expected_ssid=None):
    path = f"::/config/network/wifi.{slot}.cfg"
    data = run("mtype", "-i", volume, path, capture_output=True).stdout
    marker, length, revision, payload, reserved, checksum = struct.unpack("<4sIQ128sII", data)
    assert marker == b"WFI1" and revision > 0 and reserved == 0
    assert zlib.crc32(data[4:-4]) == checksum
    if expected_ssid is None:
        assert length == 0 and payload == bytes(len(payload))
    else:
        assert payload[:length].startswith(b"ssid=" + expected_ssid + b"\npsk=")
    return data


def corrupt_fat_slot(work, volume, slot, contents, offset):
    damaged = work / "damaged.cfg"
    changed = bytearray(contents)
    changed[offset] ^= 0xff
    damaged.write_bytes(changed)
    run("mcopy", "-o", "-i", volume, damaged, f"::/config/network/wifi.{slot}.cfg")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ext4-stage", required=True, type=Path)
    parser.add_argument("--fat32-stage", required=True, type=Path)
    args = parser.parse_args()
    work = Path(tempfile.mkdtemp(prefix="xj380-wifi-profile-qemu-"))
    print("Wi-Fi persistence workspace:", work, flush=True)
    build_test_kernel(work)
    ext4 = make_disk(work, args.ext4_stage, "ext4")
    boot(work, ext4, "ext4-save")
    verify_ext4(work, ext4, saved=True)
    boot(work, ext4, "ext4-read-forget")
    verify_ext4(work, ext4, saved=False)
    fat32 = make_disk(work, args.fat32_stage, "fat32")
    volume = f"{fat32}@@1048576"
    boot(work, fat32, "fat32-save")
    read_fat_slot(volume, 0, expected_ssid=b"XJ380 synthetic profile")
    latest = read_fat_slot(volume, 1, expected_ssid=b"XJ380 newer profile")
    legacy = work / "legacy.conf"
    legacy.write_bytes(b"ssid=old-manual-profile\npsk=synthetic-secret\n")
    run("mcopy", "-o", "-i", volume, legacy, "::/config/network/wifi.conf")
    boot(work, fat32, "fat32-read-newest")
    assert read_fat_slot(volume, 1, expected_ssid=b"XJ380 newer profile") == latest
    corrupt_fat_slot(work, volume, 1, latest, 16)
    boot(work, fat32, "fat32-fallback-forget")
    disabled = read_fat_slot(volume, 0)
    assert read_fat_slot(volume, 1) == disabled
    inspected = subprocess.run(["mdir", "-i", volume, "::/config/network/wifi.conf"], capture_output=True, text=True)
    assert inspected.returncode and "not found" in inspected.stderr.lower(), inspected.stderr
    corrupt_fat_slot(work, volume, 0, disabled, 0)
    boot(work, fat32, "fat32-disabled-fallback")
    assert read_fat_slot(volume, 0) == read_fat_slot(volume, 1) == disabled


if __name__ == "__main__":
    main()
