# SPDX-License-Identifier: Apache-2.0
"""Run actual large-volume VFS operations on disposable AHCI/NVMe sparse clones.

Consumes completed builds and an immutable 32 GiB high-group fixture from
test_native_ext4_large. Never builds production outputs or changes input media.
The disposable kernel contains the explicit probe; it must power off normally.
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

from ext4_sparse_image import clone_sparse, sparse_fingerprint
from run_native_ext4_format_qemu import ROOT, canonical_command, digest, run, validate_boot_source


def execute(work, command):
    events, buffer = [], b""
    with (work / "qemu.log").open("w") as log:
        vm = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log,
                              bufsize=0, cwd=ROOT, env={**os.environ, "TMPDIR": str(work)})

        def receive(timeout=10):
            nonlocal buffer
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                if b"\n" in buffer:
                    line, buffer = buffer.split(b"\n", 1)
                    return json.loads(line)
                if select.select([vm.stdout], [], [], .1)[0]:
                    chunk = os.read(vm.stdout.fileno(), 65536)
                    if not chunk:
                        return None
                    buffer += chunk
            raise TimeoutError("QMP response timeout")

        def request(name, arguments=None):
            value = {"execute": name}
            if arguments is not None:
                value["arguments"] = arguments
            vm.stdin.write(json.dumps(value).encode() + b"\n")
            while True:
                value = receive()
                assert value is not None
                if "event" in value:
                    events.append(value)
                else:
                    assert "return" in value, value
                    return value["return"]

        try:
            assert "QMP" in receive()
            request("qmp_capabilities")
            start, entered, reported = time.monotonic(), False, 0
            while vm.poll() is None and time.monotonic() - start < 360:
                content = (work / "serial.log").read_text(errors="replace") if (work / "serial.log").exists() else ""
                assert "EXT4_LARGE FAIL" not in content and "Page fault virtual address (cr2)" not in content
                if not entered and time.monotonic() - start > 8:
                    request("human-monitor-command", {"command-line": "sendkey ret"})
                    entered = True
                if time.monotonic() - reported > 30:
                    print("large-volume VM elapsed", round(time.monotonic() - start), flush=True)
                    reported = time.monotonic()
                if select.select([vm.stdout], [], [], .1)[0]:
                    value = receive()
                    if value is not None and "event" in value:
                        events.append(value)
                time.sleep(.1)
            assert vm.wait(timeout=5) == 0, "large-volume worker did not power off"
            while True:
                value = receive()
                if value is None:
                    break
                if "event" in value:
                    events.append(value)
            assert any(e.get("event") == "SHUTDOWN" and e.get("data", {}).get("guest") and
                       e.get("data", {}).get("reason") == "guest-shutdown" for e in events)
            content = (work / "serial.log").read_text(errors="replace")
            assert "EXT4_LARGE DONE PASS" in content and "failures=0" in content
            assert "EXT4: power cleanup complete (0)" in content
        finally:
            if vm.poll() is None:
                vm.kill()
                vm.wait(timeout=10)
            (work / "qmp-events.json").write_text(json.dumps(events, indent=2))
    return {"guest_shutdown": True, "returncode": 0, "host_quit_used": False,
            "checks": content.count("EXT4_LARGE PASS")}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--boot-image", type=Path, required=True)
    parser.add_argument("--data-image", type=Path, required=True)
    args = parser.parse_args()
    boot_source, data_source = args.boot_image.resolve(strict=True), args.data_image.resolve(strict=True)
    validate_boot_source(boot_source)
    work = Path(tempfile.mkdtemp(prefix="xj380-large-ext4-qemu-"))
    print("Large ext4 QEMU workspace:", work, flush=True)
    source_before = sparse_fingerprint(data_source)
    assert source_before["logical_bytes"] == 32 << 30
    originals = {str(p): digest(p) for p in (boot_source, ROOT / "out/kernel.krl", ROOT / "out/BOOTX64.efi")}
    compile_command = canonical_command("out/special/main.o")
    compile_command[compile_command.index("-c") + 1] = str(ROOT / "tests/ext4_large_kernel_probe.cpp")
    compile_command[compile_command.index("-o") + 1] = str(work / "probe.o")
    compile_command[compile_command.index("-MF") + 1] = str(work / "probe.d")
    run(*compile_command, cwd=ROOT)
    link = canonical_command("out/kernel.krl")
    link[link.index("-o") + 1] = str(work / "probe.krl")
    run(*link, "--wrap=_Z10mount_rootv", work / "probe.o", cwd=ROOT)
    boot = work / "boot.img"
    clone_sparse(boot_source, boot)
    image = str(boot) + "@@1048576"
    for source, destination in ((work / "probe.krl", "::/system/kernel.krl"),
                                (ROOT / "out/BOOTX64.efi", "::/EFI/BOOT/BOOTX64.EFI"),
                                (ROOT / "out/graphics.sys", "::/system/mod/graphics.sys")):
        run("mcopy", "-o", "-i", image, source, destination)
    disks = {bus: work / (bus + ".img") for bus in ("ahci", "nvme")}
    for disk in disks.values():
        clone_sparse(data_source, disk)
    command = ["qemu-system-x86_64", "-machine", "q35", "-accel", "tcg", "-cpu", "max", "-m", "4096", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "none", "-qmp", "stdio",
               "-serial", "file:" + str(work / "serial.log"), "-no-reboot", "-nic", "none",
               "-device", "ahci,id=ahci", "-drive", f"if=none,id=boot,format=raw,file={boot}",
               "-device", "ide-hd,bus=ahci.0,drive=boot,bootindex=0",
               "-drive", f"if=none,id=a,format=raw,cache=writeback,file={disks['ahci']}",
               "-device", "ide-hd,bus=ahci.1,drive=a",
               "-drive", f"if=none,id=n,format=raw,cache=writeback,file={disks['nvme']}",
               "-device", "nvme,drive=n,serial=XJ380-LARGE"]
    report = {"work": str(work), "inputs": originals, "source_sparse_fingerprint": source_before,
              "source_fingerprint_is_whole_image_sha256": False, "probe_kernel": True,
              "production_kernel_sha256": originals[str(ROOT / "out/kernel.krl")]}
    try:
        report["vm"] = execute(work, command)
        for bus, disk in disks.items():
            fsck = run("e2fsck", "-fn", disk, timeout=120)
            (work / (bus + "-fsck.log")).write_bytes(fsck.stdout + fsck.stderr)
            data = run("debugfs", "-R", "cat /qemu-large-proof", disk).stdout
            assert data == bytes((i * 31 + 9) % 251 for i in range(4097))
            inode = run("debugfs", "-R", "stat /qemu-large-proof", disk).stdout
            assert re.search(rb"User:\s+123\b", inode) and re.search(rb"Group:\s+456\b", inode), inode
            assert re.search(rb"Mode:\s+0640\b", inode), inode
            (work / (bus + "-inode.txt")).write_bytes(inode)
            for removed in ("/qemu-created", "/qemu-unlinked"):
                missing = run("debugfs", "-R", "stat " + removed, disk)
                assert b"File not found" in missing.stderr, missing.stdout + missing.stderr
            physical = int(run("debugfs", "-R", "bmap /qemu-large-proof 0", disk).stdout.strip())
            assert physical // 32768 >= 128, physical
            ea = work / (bus + "-xattr.bin")
            run("debugfs", "-R", f"ea_get -f {ea} /qemu-large-proof user.large-volume", disk)
            assert ea.read_bytes() == bytes((i * 37 + 7) % 256 for i in range(600))
            report[bus] = {"linux_fsck_exit": 0, "exact_file_and_xattr": True,
                           "first_data_block": physical, "first_data_group": physical // 32768,
                           "sparse_fingerprint": sparse_fingerprint(disk)}
        report["result"] = "PASS"
    finally:
        source_after = sparse_fingerprint(data_source)
        for key in ("logical_bytes", "nonzero_page_fingerprint", "mtime_ns", "ctime_ns"):
            assert source_before[key] == source_after[key], key
        for path, value in originals.items():
            assert digest(Path(path)) == value, "input/production artifact changed"
        (work / "results.json").write_text(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
