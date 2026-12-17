#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run unchanged Bash/Fastfetch on a disposable clone of a bound ext4 image."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import struct
import sys
import tempfile
import time

from run_bound_root_qemu import ROOT, ROOT_TYPE, ESP_TYPE, clone, copy_range, gpt, put_range

sys.path.insert(0, str(ROOT))
from tools.build_guard import require_unlocked
from tools.make_pak import crc32c


def run(*arguments):
    return subprocess.run([str(item) for item in arguments], check=True, capture_output=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--kernel", type=Path, help="replace both root and ESP kernels in the clone")
    parser.add_argument("--netserver", type=Path, help="replace the clone's network module")
    parser.add_argument("--timeout", type=float, default=180)
    args = parser.parse_args()
    require_unlocked(ROOT)
    image = args.image.resolve(strict=True)
    original = image.stat()
    work = Path(tempfile.mkdtemp(prefix="xj380-fastfetch-qemu-"))
    print("Fastfetch QEMU workspace:", work, flush=True)
    run("clang++", "-O2", "-std=c++17", "-ffreestanding", "-fno-builtin", "-fno-pie", "-fno-stack-protector",
        "-fno-exceptions", "-fno-rtti", "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-nostdinc",
        "-I", ROOT / "user/xapi/include", "-I", ROOT / "include", "-c", ROOT / "tests/fastfetch_runtime_probe.cpp",
        "-o", work / "probe.o")
    run("ld", "-Ttext=0x400000", "-e", "_start", "--build-id=none", "-z", "noexecstack",
        work / "probe.o", "-o", work / "probe.elf")
    disk = work / "system.img"
    clone(image, disk)
    _, partitions = gpt(disk)
    root, = [part for part in partitions if part["type"] == ROOT_TYPE]
    esp, = [part for part in partitions if part["type"] == ESP_TYPE]
    root_image = work / "root.img"
    copy_range(disk, root_image, root["offset"], root["size"])

    def debug(command):
        return run("debugfs", "-w", "-R", command, root_image)

    config = work / "fastfetch-v6-config.json"
    config.write_text(json.dumps({"modules": [{"type": "LocalIP", "showIpv6": True, "defaultRouteOnly": False}]}))
    files = [(work / "probe.elf", "/apps/system/login/login.elf"), (config, "/fastfetch-v6-config.json")]
    if args.kernel:
        files.append((args.kernel.resolve(strict=True), "/system/kernel.krl"))
    if args.netserver:
        files.append((args.netserver.resolve(strict=True), "/system/mod/netserver.sys"))
    for source, destination in files:
        debug("rm " + destination)
        result = debug(f"write {source} {destination}")
        assert b"Allocated inode:" in result.stdout, result.stderr
        debug(f"set_inode_field {destination} mode 0100755")
    put_range(root_image, disk, root["offset"])
    if args.kernel:
        volume = str(disk) + "@@" + str(esp["offset"])
        binding = work / "root.bin"
        run("mcopy", "-i", volume, "::/EFI/XJ380/root.bin", binding)
        descriptor = bytearray(binding.read_bytes())
        assert len(descriptor) == 96 and descriptor[:8] == b"XJROOT01"
        assert crc32c(descriptor[:92]) == struct.unpack_from("<I", descriptor, 92)[0]
        kernel = args.kernel.resolve().read_bytes()
        struct.pack_into("<QI", descriptor, 80, len(kernel), crc32c(kernel))
        struct.pack_into("<I", descriptor, 92, crc32c(descriptor[:92]))
        binding.write_bytes(descriptor)
        run("mcopy", "-o", "-i", volume, args.kernel.resolve(), "::/system/kernel.krl")
        run("mcopy", "-o", "-i", volume, args.kernel.resolve(), "::/EFI/XJ380/kernel.krl")
        run("mcopy", "-o", "-i", volume, binding, "::/EFI/XJ380/root.bin")

    serial = work / "serial.log"
    command = ["qemu-system-x86_64", "-machine", "q35", "-accel", "tcg", "-cpu", "max", "-m", "2048", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
               "-serial", "file:" + str(serial), "-object", "rng-builtin,id=rng0", "-device", "virtio-rng-pci,rng=rng0",
               "-netdev", "user,id=net0", "-device", "e1000,netdev=net0",
               "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback", "-device", "ahci,id=ahci",
               "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    result = {"result": "FAIL", "serial": str(serial)}
    with (work / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                   cwd=ROOT, env={**os.environ, "TMPDIR": str(work)})
        try:
            deadline = time.monotonic() + args.timeout
            entered = False
            while time.monotonic() < deadline:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                assert process.poll() is None, (work / "qemu.log").read_text()
                for failure in ("FASTFETCH_PROBE FAIL", "Page fault virtual address", "Kernel Panic",
                                "clock not supported(5)", "ROOT_KERNEL_MISMATCH"):
                    assert failure not in content, content[-9000:]
                if not entered and "XJ380 Boot Manager" in content:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                if "FASTFETCH_PROBE PASS" in content:
                    assert content.count("FASTFETCH_PROBE case-complete") == 6, content[-9000:]
                    result["guest_completed"] = True
                    break
                time.sleep(.2)
            else:
                raise AssertionError("Fastfetch guest timeout: " + str(serial) + "\n" + content[-9000:])
        finally:
            if process.poll() is None:
                process.stdin.write("quit\n")
                process.stdin.flush()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
            result["source_image_unchanged"] = (image.stat().st_size, image.stat().st_mtime_ns) == (
                original.st_size, original.st_mtime_ns)
            (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    copy_range(disk, root_image, root["offset"], root["size"])
    for name in ("os", "localip", "repeat", "v6", "packaged"):
        data = run("debugfs", "-R", f"cat /fastfetch-{name}.json", root_image).stdout.decode()
        (work / f"fastfetch-{name}.json").write_text(data)
        modules = json.loads(data)
        assert len(modules) == 1 and "error" not in modules[0], modules
        if name != "os":
            interface, = [item for item in modules[0]["result"] if item["name"] == "e0"]
            assert interface["ipv4"] == "10.0.2.15/24", modules
            assert interface["defaultRoute"]["ipv4"] is True, modules
            if name == "v6":
                assert interface["ipv6"].startswith("fe80::"), modules
                assert interface["defaultRoute"]["ipv6"] is True, modules
    plain = run("debugfs", "-R", "cat /fastfetch-default.txt", root_image).stdout.decode()
    (work / "fastfetch-default.txt").write_text(plain)
    assert "10.0.2.15" in plain, plain
    assert result["source_image_unchanged"]
    result["result"] = "PASS"
    (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
