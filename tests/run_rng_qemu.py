# SPDX-License-Identifier: Apache-2.0
"""Test production kernel/SDK/account crypto on owned image clones, never the source image."""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]


def run(*args, **kwargs):
    return subprocess.run(list(map(str, args)), check=True, **kwargs)


def command(target):
    output = subprocess.check_output([str(ROOT / "ninja"), "-f", "build.ninja", "-t", "commands", target],
                                     cwd=ROOT, text=True)
    return shlex.split(output.strip().splitlines()[-1].rsplit(" && ", 1)[-1])


def system_spec(disk):
    # New images have a FAT ESP followed by a distinct system partition.
    # Legacy one-volume images have only the first FAT partition.
    with disk.open("rb") as stream:
        stream.seek(512)
        header = stream.read(512)
        assert header[:8] == b"EFI PART", "expected a GPT test image"
        table, count, stride = struct.unpack_from("<QII", header, 72)
        assert count <= 4096 and 128 <= stride <= 4096
        stream.seek(table * 512)
        entries = [stream.read(stride) for _ in range(count)]
    partitions = [entry for entry in entries if any(entry[:16])]
    assert partitions
    system_partition = partitions[1] if len(partitions) > 1 else partitions[0]
    root_offset = struct.unpack_from("<Q", system_partition, 32)[0] * 512
    with disk.open("rb") as stream:
        stream.seek(root_offset)
        sector = stream.read(512)
    assert sector[82:90] == b"FAT32   ", "build a FAT32 test fixture with VDISK_FS=fat32"
    return str(disk) + "@@" + str(root_offset)


def execute(work, name, cpu, device, secure, image, timeout, memory_mib=4096):
    case = work / name
    case.mkdir()
    compile_args = command("out/login/login.o")
    compile_args[compile_args.index("-c") + 1] = str(ROOT / "tests/rng_runtime_probe.cpp")
    compile_args[compile_args.index("-o") + 1] = str(case / "probe.o")
    compile_args[compile_args.index("-MF") + 1] = str(case / "probe.d")
    compile_args.append("-DRNG_EXPECT_SECURE=" + str(int(secure)))
    run(*compile_args, cwd=ROOT)
    link = command("out/login.elf")
    link[link.index("-o") + 1] = str(case / "probe.elf")
    link[link.index("out/login/login.o")] = str(case / "probe.o")
    run(*link, cwd=ROOT)
    disk = case / "system.img"
    run("cp", "--reflink=auto", "--sparse=always", "--", image, disk)
    disk.chmod(disk.stat().st_mode | 0o200)
    spec = system_spec(disk)
    for suffix in ("", ".pending", ".commit"):
        subprocess.run(["mdel", "-i", spec, "::/system/config/usereg.dat" + suffix],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for source, target in ((ROOT / "out/kernel.krl", "/system/kernel.krl"),
                           (ROOT / "out/graphics.sys", "/system/mod/graphics.sys"),
                           (ROOT / "out/netserver.sys", "/system/mod/netserver.sys"),
                           (case / "probe.elf", "/apps/system/login/login.elf")):
        run("mcopy", "-o", "-i", spec, source, "::" + target)
    serial = case / "serial.log"
    args = ["qemu-system-x86_64", "-machine", "q35", "-accel", "tcg", "-cpu", cpu,
            "-m", str(memory_mib), "-smp", "4", "-bios", str(ROOT / "OVMF.fd"), "-display", "none",
            "-monitor", "stdio", "-no-reboot", "-serial", "file:" + str(serial), "-nic", "none",
            "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback",
            "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    if device:
        args += ["-object", "rng-builtin,id=rng0", "-device", device + ",rng=rng0"]
    (case / "command.json").write_text(json.dumps(args, indent=2) + "\n")
    with (case / "qemu.log").open("w") as output:
        process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True, cwd=ROOT)
        try:
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                assert "RNG_PROBE FAIL" not in content, content[-6000:]
                if "RNG_PROBE PASS" in content:
                    source = [line for line in content.splitlines() if "rng: secure source=" in line][-1]
                    if device and cpu.startswith("qemu64,-"):
                        assert "source=virtio-rng" in source, source
                    if cpu == "max":
                        assert "source=rdseed" in source, source
                    if "+rdrand" in cpu and not device:
                        assert "source=rdrand" in source, source
                    if not secure:
                        assert "source=unavailable" in source, source
                    (case / "result.json").write_text(json.dumps({"result": "PASS", "source": source,
                                                                  "account_created": secure}, indent=2) + "\n")
                    print(name + ": PASS, " + source, flush=True)
                    return
                assert process.poll() is None, (case / "qemu.log").read_text()
                time.sleep(0.25)
            raise AssertionError("QEMU timeout: " + str(case) + "\n" + content[-6000:])
        finally:
            if process.poll() is None:
                process.stdin.write("quit\n")
                process.stdin.flush()
                try:
                    process.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def gui_login(case, timeout=180, create_first=False):
    """Exercise first-account creation or cold login through the production UI."""
    work = case / ("gui-create" if create_first else "gui-login")
    work.mkdir()
    disk = work / "system.img"
    run("cp", "--reflink=auto", "--sparse=always", "--", case / "system.img", disk)
    disk.chmod(disk.stat().st_mode | 0o200)
    spec = system_spec(disk)
    run("mcopy", "-o", "-i", spec, ROOT / "out/login.elf", "::/apps/system/login/login.elf")
    if create_first:
        # The source case has a known disposable account. Remove it only from
        # this owned clone so the real UI enters its first-administrator flow.
        run("mdel", "-i", spec, "::/system/config/usereg.dat")
        for suffix in (".pending", ".commit"):
            subprocess.run(["mdel", "-i", spec, "::/system/config/usereg.dat" + suffix],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    args = json.loads((case / "command.json").read_text())
    args = [value.replace(str(case / "system.img"), str(disk)).replace(str(case / "serial.log"), str(work / "serial.log"))
            for value in args]
    serial = work / "serial.log"
    def content():
        return serial.read_text(errors="replace") if serial.exists() else ""
    with (work / "qemu.log").open("w") as output:
        process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True, cwd=ROOT)
        try:
            deadline = time.monotonic() + timeout
            while "Creating User Thread. Thread Name: login" not in content():
                assert process.poll() is None
                assert time.monotonic() < deadline, content()[-4000:]
                time.sleep(0.25)
            time.sleep(6)
            password = "Disposable-Rng-Probe-123"
            text = "rnggui\t" + password + "\t" + password if create_first else password
            for char in text:
                key = {"-": "minus", "\t": "tab"}.get(char)
                if key is None:
                    key = "shift-" + char.lower() if char.isupper() else char
                process.stdin.write("sendkey " + key + "\n")
                process.stdin.flush()
                time.sleep(0.12)
            process.stdin.write("sendkey ret\n")
            process.stdin.flush()
            while "graphics: desktop launch pid=" not in content() or "graphics: dock launch attempt=" not in content():
                assert process.poll() is None
                assert time.monotonic() < deadline, content()[-4000:]
                time.sleep(0.25)
            time.sleep(3)
            process.stdin.write("screendump " + str(work / "desktop.ppm") + "\n")
            process.stdin.flush()
            time.sleep(1)
            (work / "result.json").write_text(json.dumps({"result": "PASS", "production_login": True,
                "cpu": "qemu64", "entropy": "virtio-rng", "desktop_and_dock": True,
                "first_account_created": create_first,
                "termination": "host monitor quit; no clean guest shutdown claim"}, indent=2) + "\n")
            action = "first-account creation" if create_first else "login"
            print("Production GUI " + action + ": PASS, desktop and dock", flush=True)
        finally:
            if process.poll() is None:
                process.stdin.write("quit\n")
                process.stdin.flush()
                try:
                    process.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True, help="current FAT32 test image, cloned before changes")
    parser.add_argument("--memory-mib", type=int, default=4096)
    parser.add_argument("--timeout", type=int, default=300)
    parser.add_argument("--case", choices=("modern", "legacy", "rdrand", "rdseed", "software"), action="append")
    parser.add_argument("--gui-login", action="store_true", help="test production login and first-account creation")
    args = parser.parse_args()
    assert args.memory_mib >= 512
    def image_digest():
        digest = hashlib.sha256()
        with args.image.open("rb") as stream:
            while chunk := stream.read(1048576):
                digest.update(chunk)
        return digest.hexdigest()
    original_digest = image_digest()
    work = Path(tempfile.mkdtemp(prefix="xj380-rng-qemu-"))
    print("RNG QEMU artifacts:", work, flush=True)
    cases = {
        "modern": ("qemu64,-rdseed,-rdrand", "virtio-rng-pci,disable-legacy=on", True),
        "legacy": ("qemu64,-rdseed,-rdrand", "virtio-rng-pci,disable-modern=on", True),
        "rdrand": ("qemu64,+rdrand,-rdseed", None, True),
        "rdseed": ("max", "virtio-rng-pci", True),
        "software": ("qemu64,-rdseed,-rdrand", None, False),
    }
    for name in args.case or cases:
        execute(work, name, *cases[name], args.image.resolve(), args.timeout, args.memory_mib)
    if args.gui_login:
        assert (work / "modern/result.json").is_file(), "GUI regression requires --case modern"
        gui_login(work / "modern", args.timeout)
        gui_login(work / "modern", args.timeout, create_first=True)
    assert image_digest() == original_digest, "source image was changed during regression"
    (work / "result.json").write_text(json.dumps({"result": "PASS", "cases": args.case or list(cases),
        "source_image_unchanged": True, "source_sha256": original_digest, "memory_mib": args.memory_mib}, indent=2) + "\n")


if __name__ == "__main__":
    main()
