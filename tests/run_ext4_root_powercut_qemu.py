# SPDX-License-Identifier: Apache-2.0
"""Cut a bound system-root commit, replay independently, then cold-boot it.

Requires a completed product build and its full ext4 staging tree. All kernels,
images and logs are disposable; the default image and build outputs are read only.
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from run_native_ext4_qemu import ROOT, ninja_command, run
from run_bound_root_qemu import ROOT_TYPE, clone, copy_range, gpt

sys.path.insert(0, str(ROOT))
from tools.qemu_acceleration import cpu_arguments


def boot(work, disk, bus, recovery, cpu):
    phase = "recovery" if recovery else "cut"
    serial = work / (phase + ".serial.log")
    debug = work / (phase + ".debug.log")
    command = ["qemu-system-x86_64", "-machine", "q35", *cpu, "-m", "2048", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
               "-debugcon", "file:" + str(debug), "-global", "isa-debugcon.iobase=0xe9",
               "-serial", "file:" + str(serial), "-nic", "none",
               "-drive", f"if=none,id=rootdisk,format=raw,file={disk},cache=writeback"]
    if bus == "ahci":
        command += ["-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=rootdisk,bootindex=0"]
    else:
        command += ["-device", "nvme,drive=rootdisk,serial=XJ380-ROOT-CUT,bootindex=0"]
    (work / (phase + ".command.json")).write_text(json.dumps(command, indent=2))
    with (work / (phase + ".qemu.log")).open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                   cwd=ROOT, env=dict(os.environ, TMPDIR=str(work)))
        started = time.monotonic()
        entered = False
        try:
            while time.monotonic() - started < 240:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                assert "EXT4_ROOT_CUT FAIL" not in content, content[-12000:]
                assert "Bound ext4 root refused" not in content, content[-12000:]
                if not recovery and "EXT4_ROOT_CUT COMMIT_DURABLE_BEFORE_CHECKPOINT" in content:
                    process.kill()
                    process.wait(timeout=5)
                    assert process.returncode == -9
                    return {"sigkill_after_commit": True, "serial": str(serial)}
                if process.poll() is not None:
                    content = serial.read_text(errors="replace")
                    assert recovery and process.returncode == 0, (phase, process.returncode, content[-12000:])
                    assert "EXT4_ROOT_CUT PASS native-recovery-data-size-owner-mode" in content, content[-12000:]
                    cleanup = debug.read_bytes()
                    assert cleanup == b"EXT4_ROOT_CUT CLEAN\n", cleanup[-1024:]
                    return {"native_recovery": True, "graceful_poweroff": True, "returncode": 0,
                            "serial": str(serial), "cleanup": str(debug)}
                if not entered and time.monotonic() - started > 8:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                time.sleep(0.1)
            raise AssertionError("root power-cut/recovery boot timeout: " + str(serial))
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)


def check_partition(image, expected, work):
    result = run("debugfs", "-R", "cat /__ext4_root_power_created", image, capture_output=True)
    assert result.stdout == expected, (image, len(result.stdout), len(expected))
    information = run("debugfs", "-R", "stat /__ext4_root_power_created", image, capture_output=True).stdout
    assert b"Mode:  0600" in information and b"User:   123" in information and b"Group:   456" in information
    run("e2fsck", "-fn", image, stdout=subprocess.DEVNULL)
    with image.open("rb") as stream:
        stream.seek(1024)
        superblock = stream.read(1024)
    assert not int.from_bytes(superblock[0x60:0x64], "little") & 4
    assert not int.from_bytes(superblock[0xe8:0xec], "little")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stage", type=Path, required=True)
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--buses", nargs="+", choices=("ahci", "nvme"), default=["ahci", "nvme"])
    arguments = parser.parse_args()
    cpu = cpu_arguments(arguments.accel)
    work = Path(tempfile.mkdtemp(prefix="xj380-root-powercut-qemu-"))
    print("Root power-cut workspace:", work, flush=True)
    compile_command = ninja_command("out/special/main.o")
    compile_command[compile_command.index("-c") + 1] = str(ROOT / "tests/ext4_root_powercut_probe.cpp")
    compile_command[compile_command.index("-o") + 1] = str(work / "probe.o")
    compile_command[compile_command.index("-MF") + 1] = str(work / "probe.d")
    run(*compile_command, cwd=ROOT)
    link = ninja_command("out/kernel.krl")
    link[link.index("-o") + 1] = str(work / "kernel.krl")
    run(*link, "--wrap=_Z10mount_rootv", "--wrap=_Z9vfs_writeP8vfs_nodePvmm",
        "--wrap=_Z9vfs_ioctlP8vfs_nodemPv", "--wrap=_Z17ext4fs_finish_allv", work / "probe.o", cwd=ROOT)
    stage = work / "root"
    run("cp", "-a", "--reflink=auto", "--", arguments.stage, stage)
    run("cp", "--", work / "kernel.krl", stage / "system/kernel.krl")
    for name in ("SOURCE.json", "PROVENANCE.md"):
        run("cp", "--", ROOT / "OpenXJ380/driver/fs/ext4" / name, stage / "system/licenses/native-ext4" / name)
    spec = importlib.util.spec_from_file_location("disk_builder", ROOT / "OpenXJ380/tools/make_disk_image.py")
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    base = work / "base.img"
    builder.build_image(stage, base, filesystem="ext4", size_mib=1024, esp_mib=64)
    original = bytes((i * 79 + 7) % 256 for i in range(12000))
    expected = original + bytes(20037 - len(original)) + b"root-durable-growth"
    results = []
    for bus in arguments.buses:
        case = work / bus
        case.mkdir()
        disk = case / "system.img"
        clone(base, disk)
        _, entries = gpt(disk)
        root = next(entry for entry in entries if entry["type"] == ROOT_TYPE)
        cut = boot(case, disk, bus, False, cpu)
        independent = case / "linux-replay.img"
        copy_range(disk, independent, root["offset"], root["size"])
        before = run("debugfs", "-R", "cat /__ext4_root_power_created", independent, capture_output=True)
        assert before.stdout == original, "checkpoint data changed before the observed cut"
        # The probe syncs immediately before growing the file. Verify the first
        # alternating run and its guard on disk before either reader replays it.
        journal = run("debugfs", "-R", "cat <8>", independent, capture_output=True).stdout
        assert journal[:4] == bytes.fromhex("c03b3998") and int.from_bytes(journal[12:16], "big") == 4096
        cut["journal_start"] = int.from_bytes(journal[28:32], "big")
        assert cut["journal_start"] == 2 and journal[4096:8192] == bytes(4096)
        replay = subprocess.run(["e2fsck", "-fy", str(independent)], capture_output=True)
        assert replay.returncode in (0, 1), replay.stdout + replay.stderr
        check_partition(independent, expected, case)
        recovered = boot(case, disk, bus, True, cpu)
        final = case / "native-final.img"
        copy_range(disk, final, root["offset"], root["size"])
        check_partition(final, expected, case)
        results.append({"bus": bus, "cut": cut, "independent_linux_replay": True,
                        "cold_boot": recovered, "linux_exact_readback_and_fsck": True})
        print(bus, "root durable cut, Linux replay, native cold recovery and graceful poweroff PASS", flush=True)
    (work / "results.json").write_text(json.dumps({"result": "PASS", "results": results}, indent=2) + "\n")


if __name__ == "__main__":
    main()
